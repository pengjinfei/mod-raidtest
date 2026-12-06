#include "CombatEventBus.h"
#include "AreaDefines.h"
#include "Creature.h"
#include "CreatureAI.h"
#include "EventStore.h"
#include "AllCreatureScript.h"
#include "AllSpellScript.h"
#include "Errors.h"
#include "Log.h"
#include "Map.h"
#include "CellImpl.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "MotionMaster.h"
#include "MoveSpline.h"
#include "ObjectAccessor.h"
#include "Spell.h"
#include "SpellMgr.h"
#include "StringFormat.h"
#include "ThreatManager.h"
#include "Unit.h"
#include "UnitScript.h"
#include "PlayerScript.h"
#include "Timer.h"
#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <thread>

namespace
{
constexpr uint32 kIngvarEntry = 23954;
constexpr uint32 kSearingGazeTriggerEntry = 28265;
constexpr uint32 kTribunalProtectorEntry = 27983;
constexpr uint32 kTribunalCleaveSpell = 42724;
constexpr uint32 kTribunalStormcallerEntry = 27984;
constexpr uint32 kTribunalCustodianEntry = 27985;
constexpr uint32 kKrystallusEntry = 27977;
constexpr uint32 kDarkRuneControllerEntry = 27966;
constexpr uint32 kCrystallineShardlingEntry = 27973;
constexpr uint32 kErodedShardlingEntry = 27974;
constexpr uint32 kRighteousDefenseSpell = 31789;
constexpr uint32 kHandOfReckoningSpell = 62124;
constexpr uint32 kIngvarSmashHeroicSpell = 59706;
constexpr uint32 kIngvarDarkSmashHeroicSpell = 59709;
constexpr float kIngvarSmashConeRadians = 1.04719755f;

// Only observational provenance: a DB creature has a nonzero spawn id, while a
// temporary summon normally has spawn_id=0 and identifies its summoner. Keep it
// on the emitting creature event so room-boundary analysis does not infer origin
// from a per-instance low GUID.
std::string CreatureOriginDetail(Unit const* unit)
{
    Creature const* creature = unit ? unit->ToCreature() : nullptr;
    if (!creature)
        return {};

    return Acore::StringFormat("origin:spawn_id={} summoner={}", creature->GetSpawnId(),
        creature->GetSummonerGUID().ToString());
}

bool ShouldTraceTribunalCleave(Unit const* caster, uint32 spellId)
{
    CombatEventBus const& bus = CombatEventBus::instance();
    if (spellId != kTribunalCleaveSpell || !caster || caster->GetEntry() != kTribunalProtectorEntry ||
        caster->GetMapId() != MAP_HALLS_OF_STONE || !bus.IsActive() ||
        !sLog->ShouldLog("raidtest.tribunalcleave", LOG_LEVEL_TRACE))
        return false;

    for (auto const& ref : caster->GetMap()->GetPlayers())
        if (Player const* member = ref.GetSource(); member && bus.IsMember(member->GetGUID()))
            return true;
    return false;
}

std::string TribunalCleaveGeometry(Unit const* caster, Unit const* unit)
{
    if (!unit)
        return "none";

    std::string detail = Acore::StringFormat(
        "guid={} entry={} owner={} pos={:.3f},{:.3f},{:.3f} o={:.5f} alive={} "
        "moving={} front={} dist2d={:.3f}",
        unit->GetGUID().ToString(), unit->GetEntry(), unit->GetCharmerOrOwnerOrOwnGUID().ToString(),
        unit->GetPositionX(), unit->GetPositionY(), unit->GetPositionZ(), unit->GetOrientation(), unit->IsAlive(),
        unit->isMoving(), caster->HasInArc(3.14159265f, unit), caster->GetExactDist2d(unit));
    if (unit->movespline)
    {
        auto const end = unit->movespline->FinalDestination();
        detail += Acore::StringFormat(" spline_active={} spline={} end={:.3f},{:.3f},{:.3f}",
                                      !unit->movespline->Finalized(), unit->movespline->GetId(), end.x, end.y, end.z);
    }
    return detail;
}

void TraceKrystallusAddEngage(CombatEventBus const& bus, Unit* add, Player* healer)
{
    SpellInfo const* defense = sSpellMgr->GetSpellInfo(kRighteousDefenseSpell);
    SpellInfo const* hand = sSpellMgr->GetSpellInfo(kHandOfReckoningSpell);
    if (!defense || !hand)
        return;

    for (auto const& ref : add->GetMap()->GetPlayers())
    {
        Player* tank = ref.GetSource();
        if (!tank || tank == healer || !bus.IsMember(tank->GetGUID()) || !PlayerbotAI::IsMainTank(tank))
            continue;

        ThreatManager const& threat = add->GetThreatMgr();
        LOG_TRACE("raidtest.krystallus",
            "krystallus-add-engage app_ms={} attempt={} instance={} add={} entry={} spawn={} victim={} tank={} "
            "tank_alive={} tank_select={} tank_control_lost={} add_to_tank={:.2f} add_to_healer={:.2f} "
            "tank_to_healer={:.2f} add_los={} healer_los={} add_threat_tank={:.1f} add_threat_healer={:.1f} "
            "rd_known={} rd_cd_ms={} rd_gcd_ms={} hor_known={} hor_cd_ms={} hor_gcd_ms={}",
            getMSTime(), bus.AttemptId(), add->GetInstanceId(), add->GetGUID().GetCounter(), add->GetEntry(),
            add->ToCreature()->GetSpawnId(), healer->GetGUID().GetCounter(), tank->GetGUID().GetCounter(),
            tank->IsAlive(), tank->GetTarget().GetCounter(), tank->HasUnitState(UNIT_STATE_LOST_CONTROL),
            tank->GetDistance(add), add->GetDistance(healer), tank->GetDistance(healer),
            tank->IsWithinLOSInMap(add, VMAP::ModelIgnoreFlags::M2),
            tank->IsWithinLOSInMap(healer, VMAP::ModelIgnoreFlags::M2), threat.GetThreat(tank), threat.GetThreat(healer),
            tank->HasSpell(kRighteousDefenseSpell), tank->GetSpellHistory()->GetRemainingCooldown(kRighteousDefenseSpell),
            (defense ? tank->GetSpellHistory()->GetRemainingGlobalCooldown(defense) : 0), tank->HasSpell(kHandOfReckoningSpell),
            tank->GetSpellHistory()->GetRemainingCooldown(kHandOfReckoningSpell), (hand ? tank->GetSpellHistory()->GetRemainingGlobalCooldown(hand) : 0));
    }
}
}

// core 战斗 hooks（文件局部声明，仅在 RegisterRaidTestCombatHooks 注册，不对外暴露）。
class RaidTestSpellScript : public AllSpellScript
{
public:
    RaidTestSpellScript();
    void OnSpellCast(Spell* spell, Unit* caster, SpellInfo const* spellInfo,
                     bool skipCheck) override;
    void OnSpellCastCancel(Spell* spell, Unit* caster, SpellInfo const* spellInfo,
                           bool bySelf) override;
    void OnScaleAuraUnitAdd(Spell* spell, Unit* target, uint32 effectMask, bool checkIfValid, bool implicit,
                            uint8 auraScaleMask, TargetInfo& targetInfo) override;
};

class RaidTestUnitScript : public UnitScript
{
public:
    RaidTestUnitScript();
    void OnHeal(Unit* healer, Unit* receiver, uint32& gain) override;
    void OnDamage(Unit* attacker, Unit* victim, uint32& damage) override;
    // 只读：训练木桩（npc_training_dummy）在 DamageTaken 里把伤害改成 0，而 OnDamage 在它之后；这里先记下原始值。
    uint32 DealDamage(Unit* attacker, Unit* victim, uint32 damage, DamageEffectType damagetype) override;
    void OnUnitDeath(Unit* unit, Unit* killer) override;
    void OnUnitEnterEvadeMode(Unit* unit, uint8 evadeReason) override;
    void OnUnitEnterCombat(Unit* unit, Unit* victim) override;
    // 只读：在同一次伤害调用链里、DealDamage→OnDamage 之前记下本次伤害来自哪个法术，
    // OnDamage 取用后清掉；近战记 0。不修改 damage。
    void ModifyPeriodicDamageAurasTick(Unit* target, Unit* attacker, uint32& damage, SpellInfo const* spellInfo) override;
    void ModifySpellDamageTaken(Unit* target, Unit* attacker, int32& damage, SpellInfo const* spellInfo) override;
    void ModifyMeleeDamage(Unit* target, Unit* attacker, uint32& damage) override;
};

namespace
{
    // (attacker, victim) -> 最近一次伤害计算的法术 id 与时刻。只在世界线程读写。
    struct DamageSpellHint
    {
        uint32 spellId{0};
        uint32 atMs{0};
    };
    std::map<std::pair<ObjectGuid, ObjectGuid>, DamageSpellHint> sDamageSpellHints;
    // 同一次 Unit::DealDamage 调用链里打在训练木桩上的原始伤害（DealDamage 钩子 → AI DamageTaken 置 0 → OnDamage）。
    struct DummyRawDamage
    {
        ObjectGuid attacker;
        ObjectGuid victim;
        uint32 damage{0};
    };
    DummyRawDamage sDummyRawDamage;

    bool IsTrainingDummy(Unit const* unit)
    {
        Creature const* creature = unit ? unit->ToCreature() : nullptr;
        return creature && creature->GetScriptName() == "npc_training_dummy";
    }
    // 玩家最近一次经 OnUnitDeath 记下死亡的时刻，供 OnPlayerJustDied 去重。只在世界线程读写。
    std::map<ObjectGuid, uint32> sPlayerUnitDeathAt;
    // 同一调用链内即被取用；超过这个时间仍未取用（伤害被完全吸收等）就视为过期。
    constexpr uint32 kDamageSpellHintMaxAgeMs = 50;

    void NoteDamageSpell(Unit* attacker, Unit* target, uint32 spellId)
    {
        if (!attacker || !target || !CombatEventBus::instance().IsActive())
            return;
        // 未被取用的提示（治疗走同一周期钩子、伤害被完全吸收）不会自行消失，封顶防止无界增长。
        if (sDamageSpellHints.size() > 4096)
            sDamageSpellHints.clear();
        sDamageSpellHints[{ attacker->GetGUID(), target->GetGUID() }] = { spellId, getMSTime() };
    }

    uint32 TakeDamageSpell(Unit* attacker, Unit* victim)
    {
        if (!attacker || !victim || sDamageSpellHints.empty())
            return 0;
        auto it = sDamageSpellHints.find({ attacker->GetGUID(), victim->GetGUID() });
        if (it == sDamageSpellHints.end())
            return 0;
        DamageSpellHint const hint = it->second;
        sDamageSpellHints.erase(it);
        return getMSTimeDiff(hint.atMs, getMSTime()) <= kDamageSpellHintMaxAgeMs ? hint.spellId : 0;
    }
}

// Tribunal Gaze is a 10-second temporary trigger created at the selected
// player's current position. Capture creation in the core add-world hook: the
// normal spell hook only sees the trigger's self-cast and has no destination.
class RaidTestCreatureScript : public AllCreatureScript
{
public:
    RaidTestCreatureScript() : AllCreatureScript("RaidTestCreatureScript") { }
    void OnCreatureAddWorld(Creature* creature) override;
};

CombatEventBus& CombatEventBus::instance()
{
    static CombatEventBus instance;
    return instance;
}

#ifdef ACORE_DEBUG
void CombatEventBus::AssertWorldThread() const
{
    // debug-only 世界线程断言（Task 5 review Fix 1）：三个可变入口在调用它们之前
    // 必须处于总线创建线程（世界线程）。std::thread::id 无 operator<<，用 hash 值
    // 打印便于在日志里区分具体线程。release 下本函数与调用点整体编译为空，零开销。
    ASSERT(std::this_thread::get_id() == _ownerThread,
           "CombatEventBus: entry from thread {} but bus is confined to creating thread {} - "
           "all mutating entry points (StartAttempt/EndAttempt/Push) must run on the "
           "world thread; see CombatEventBus.h thread model",
           std::hash<std::thread::id>{}(std::this_thread::get_id()),
           std::hash<std::thread::id>{}(_ownerThread));
}
#endif

uint32 CombatEventBus::RelMs() const
{
    auto const now = std::chrono::steady_clock::now();
    return static_cast<uint32>(std::chrono::duration_cast<std::chrono::milliseconds>(
        now - _attemptStart).count());
}

bool CombatEventBus::IsMember(ObjectGuid const& guid) const
{
    if (!guid)
        return false;
    if (guid == _bossGuid || _observedGuids.count(guid))
        return true;
    return _botGuids.find(guid) != _botGuids.end();
}

std::optional<uint32> CombatEventBus::GetLastHealRelMs(ObjectGuid const& receiver) const
{
    auto const found = _lastHealRelMs.find(receiver);
    if (found == _lastHealRelMs.end())
        return std::nullopt;
    return found->second;
}

void CombatEventBus::RecordHeal(ObjectGuid const& receiver)
{
#ifdef ACORE_DEBUG
    AssertWorldThread();
#endif
    if (!_active || !receiver)
        return;

    _lastHealRelMs[receiver] = RelMs();
}

bool CombatEventBus::ShouldKeep(CombatEvent const& e) const
{
    switch (e.type)
    {
    case CombatEventType::Spell:
    case CombatEventType::Damage:
        // 波及本 attempt 实体的任意方向都收：bot/boss 施法、bot/boss 被施法、
        // bot/boss 造成/承受的伤害。世界其他实体（NPC 战斗、路过玩家）直接丢。
        return IsMember(e.source) || IsMember(e.target);

    case CombatEventType::Death:
        // 只记「本 attempt 实体（bot/boss）被击杀」。source=死亡者；
        // actor_entry == boss entry 是 Task 7 判定 boss 死亡的信号。
        return IsMember(e.source);

    case CombatEventType::BossHp:
        // 只接受当前 attempt boss 的血量采样（source 必须 == boss guid）。
        return e.source == _bossGuid;

    case CombatEventType::CombatStart:
    case CombatEventType::CombatEnd:
    case CombatEventType::Strategy:
    case CombatEventType::State:
        // attempt 级事件：全部收，语义由调用方负责。
        return true;
    }

    return true;
}

void CombatEventBus::BumpCounters(CombatEvent const& e)
{
    switch (e.type)
    {
    case CombatEventType::Spell:
        ++_evSpell;
        break;
    case CombatEventType::Damage:
        ++_evDamage;
        break;
    case CombatEventType::Death:
        ++_evDeath;
        break;
    case CombatEventType::BossHp:
        ++_evBossHp;
        break;
    case CombatEventType::CombatStart:
        ++_evCombatStart;
        break;
    case CombatEventType::CombatEnd:
        ++_evCombatEnd;
        break;
    case CombatEventType::Strategy:
        ++_evStrategy;
        break;
    case CombatEventType::State:
        ++_evState;
        break;
    }
}

void CombatEventBus::StartAttempt(uint32 attemptId, std::vector<ObjectGuid> const& botGuids,
                                  ObjectGuid const& bossGuid, uint32 bossEntry)
{
#ifdef ACORE_DEBUG
    AssertWorldThread();
#endif
    if (_active)
        EndAttempt();  // 防御：上一 attempt 未收尾则先收尾

    _attemptId = attemptId;
    _bossGuid = bossGuid;
    _bossEntry = bossEntry;
    _observedGuids.clear();
    _deadGuids.clear();
    _firstDeathRelMs.clear();
    _lastHealRelMs.clear();
    _botGuids.clear();
    _botGuids.insert(botGuids.begin(), botGuids.end());
    _attemptStart = std::chrono::steady_clock::now();
    _pending.clear();
    _evSpell = _evDamage = _evDeath = _evBossHp = 0;
    _evCombatStart = _evCombatEnd = _evStrategy = _evState = _evDropped = 0;
    _bossDeathSeen = false;  // 新 attempt 重新武装 boss 死亡确认信号
    _active = true;

    // 流开头锚点：rel_ms=0 的第一条。经过 Push 盖章（恰为起始时刻）。
    CombatEvent start;
    start.type = CombatEventType::CombatStart;
    start.detail = "bus start";
    Push(start);
}

void CombatEventBus::EndAttempt()
{
#ifdef ACORE_DEBUG
    AssertWorldThread();
#endif
    if (!_active)
        return;

    // 流收尾锚点：最后一次 Push（盖章为收尾时刻）。attempt 判定（kill/wipe/
    // timeout）归 Task 7 / ResultStore，事件流只负责给时间边界。
    CombatEvent end;
    end.type = CombatEventType::CombatEnd;
    end.detail = "bus end";
    Push(end);

    FlushToStore();

    LOG_INFO("raidtest", "CombatEventBus: attempt {} ended - spell={} damage={} death={} "
        "boss_hp={} combat_start={} combat_end={} strategy={} state={} dropped={}",
        _attemptId, _evSpell, _evDamage, _evDeath, _evBossHp, _evCombatStart, _evCombatEnd,
        _evStrategy, _evState, _evDropped);

    _active = false;
    _attemptId = 0;
    _bossGuid.Clear();
    _bossEntry = 0;
    _observedGuids.clear();
    _deadGuids.clear();
    _firstDeathRelMs.clear();
    _lastHealRelMs.clear();
    _botGuids.clear();
}

void CombatEventBus::Push(CombatEvent const& event)
{
#ifdef ACORE_DEBUG
    AssertWorldThread();
#endif
    if (!_active)
        return;  // 非采集期快路径：hooks 每世界事件都会进这里，先挡掉大部分

    if (!ShouldKeep(event))
    {
        ++_evDropped;
        return;
    }

    // boss 死亡确认（Task 7）：Death 事件且死亡者 == 当前 attempt boss 才置位。
    // 只认真实死亡事件 —— 指针丢失 / despawn 不会经过这条路径，杜绝把「boss
    // 暂时找不到」误当成「boss 已击杀」（AttemptObserver 以此区分 kill 与
    // evade/reset/瞬时失效）。
    if (event.type == CombatEventType::Death)
    {
        _deadGuids.insert(event.source);
        // emplace 只记第一次：「团灭窗口」量的是全员**相继**阵亡的首末间隔，
        // 同一成员后来的重复死亡（复活后再死）不能把这窗口重新撑开。
        _firstDeathRelMs.emplace(event.source, RelMs());
    }
    if (event.type == CombatEventType::Death && event.source == _bossGuid)
        _bossDeathSeen = true;

    CombatEvent stamped = event;
    stamped.relMs = RelMs();  // 总线统一盖章；调用方传入的 rel_ms 被忽略
    _pending.push_back(std::move(stamped));
    BumpCounters(stamped);

    if (_pending.size() >= kAutoFlushThreshold)
        FlushToStore();
}

bool CombatEventBus::FlushToStore()
{
    if (_pending.empty())
        return true;

    if (!_active)
        return false;  // 非采集期不落库（防御）

    std::vector<CombatEvent> batch;
    batch.swap(_pending);
    bool const ok = EventStore::InsertBatch(_attemptId, batch);
    if (!ok)
    {
        // InsertBatch 返回 false == 本次没有任何可入队的行（缓冲已 swap 清出，
        // 无法重试）。此前该分支日志写成 "EmptyBatch?" 有歧义——这里只可能是
        // 「存储层拒绝了本次批量」，明确标 DATA LOST 以便审计；底层 MySQL 报错
        // 由 sql.sql 日志承载（数据库线程自行输出）。
        LOG_ERROR("raidtest",
            "CombatEventBus::FlushToStore: attempt {} DB batch insert failed ({} events) - "
            "batch rolled back, DATA LOST for this flush (see sql.sql log for MySQL error)",
            _attemptId, batch.size());
    }
    return ok;
}

// ============ core hooks ============

// 施法采集：AllSpellScript::OnSpellCast（执行路径末端，不等于命中或造成伤害）。
// 不绑定 entry（IsDatabaseBound() == false），世界全部施法都会进来；
// 成员过滤在 Push 内完成，hook 只负责类型转换。
RaidTestSpellScript::RaidTestSpellScript()
    : AllSpellScript("RaidTestSpellScript",
                     {ALLSPELLHOOK_ON_CAST, ALLSPELLHOOK_ON_CAST_CANCEL, ALLSPELLHOOK_ON_SCALE_AURA_UNIT_ADD})
{
}

void RaidTestSpellScript::OnScaleAuraUnitAdd(Spell* spell, Unit* target, uint32 effectMask, bool /*checkIfValid*/,
                                             bool /*implicit*/, uint8 /*auraScaleMask*/, TargetInfo& /*targetInfo*/)
{
    Unit* caster = spell->GetCaster()->ToUnit();
    if (!ShouldTraceTribunalCleave(caster, spell->GetSpellInfo()->Id))
        return;

    // AddUnitTarget calls this hook for weapon spells too, before hit resolution.
    uint32 const atMs = getMSTime();
    CombatEventBus const& bus = CombatEventBus::instance();
    LOG_TRACE("raidtest.tribunalcleave",
              "tribunal-cleave-select app_ms={} attempt={} instance={} "
              "guard=[{}] primary=[{}] selected=[{}] mask={}",
              atMs, bus.AttemptId(), caster->GetInstanceId(), TribunalCleaveGeometry(caster, caster),
              TribunalCleaveGeometry(caster, spell->m_targets.GetUnitTarget()), TribunalCleaveGeometry(caster, target),
              effectMask);
    for (auto const& ref : caster->GetMap()->GetPlayers())
    {
        Player const* member = ref.GetSource();
        if (member && bus.IsMember(member->GetGUID()))
            LOG_TRACE("raidtest.tribunalcleave",
                      "tribunal-cleave-member app_ms={} attempt={} guard={} "
                      "selected={} member=[{}]",
                      atMs, bus.AttemptId(), caster->GetGUID().ToString(), target->GetGUID().ToString(),
                      TribunalCleaveGeometry(caster, member));
    }
}

void RaidTestSpellScript::OnSpellCast(Spell* spell, Unit* caster, SpellInfo const* spellInfo,
                                      bool /*skipCheck*/)
{
    CombatEventBus& bus = CombatEventBus::instance();
    if (!bus.IsActive())
        return;

    CombatEvent e;
    e.type = CombatEventType::Spell;
    e.spellId = spellInfo->Id;
    if (caster)
    {
        e.source = caster->GetGUID();
        if (caster->IsCreature())
            e.actorEntry = caster->GetEntry();
    }
    if (Unit* target = spell->m_targets.GetUnitTarget())
        e.target = target->GetGUID();
    e.detail = CreatureOriginDetail(caster);
    e.detail += Acore::StringFormat("{}cast:cast_ms={}", e.detail.empty() ? "" : " ", spell->GetCastTime());
    if (spell->m_targets.HasDst())
    {
        auto const* dst = spell->m_targets.GetDstPos();
        e.detail += Acore::StringFormat(" dst={:.2f},{:.2f},{:.2f}",
            dst->GetPositionX(), dst->GetPositionY(), dst->GetPositionZ());
    }
    // 只关联显式目标；没有匹配时保留未知，不能把它当作命中。
    for (auto const& targetInfo : *spell->GetUniqueTargetInfo())
        if (e.target && targetInfo.targetGUID == e.target)
        {
            e.detail += Acore::StringFormat(" miss={} reflect={}",
                uint32(targetInfo.missCondition), uint32(targetInfo.reflectResult));
            break;
        }
    bus.Push(e);

    if (ShouldTraceTribunalCleave(caster, spellInfo->Id))
        for (auto const& targetInfo : *spell->GetUniqueTargetInfo())
            LOG_TRACE("raidtest.tribunalcleave",
                      "tribunal-cleave-result app_ms={} attempt={} guard={} "
                      "primary={} target={} miss={} "
                      "reflect={} mask={}",
                      getMSTime(), bus.AttemptId(), caster->GetGUID().ToString(),
                      spell->m_targets.GetUnitTargetGUID().ToString(), targetInfo.targetGUID.ToString(),
                      uint32(targetInfo.missCondition), uint32(targetInfo.reflectResult), targetInfo.effectMask);

    // Both smash spells use a null explicit target, so the ordinary spell event
    // cannot say which players were selected. Persist each resolved per-target
    // outcome for the isolated heroic Ingvar diagnostic instead.
    if ((spellInfo->Id != kIngvarSmashHeroicSpell && spellInfo->Id != kIngvarDarkSmashHeroicSpell) || !caster ||
        !caster->IsCreature() || caster->GetEntry() != kIngvarEntry)
        return;

    for (auto const& targetInfo : *spell->GetUniqueTargetInfo())
    {
        if (!bus.IsMember(targetInfo.targetGUID))
            continue;

        CombatEvent target;
        target.type = CombatEventType::State;
        target.source = caster->GetGUID();
        target.target = targetInfo.targetGUID;
        target.actorEntry = kIngvarEntry;
        target.spellId = spellInfo->Id;
        Unit* targetUnit = ObjectAccessor::GetUnit(*caster, targetInfo.targetGUID);
        target.detail = Acore::StringFormat(
            "ingvar_{}smash_target:miss={} reflect={} effect_mask={} dist={} front_60={} behind_boss={} moving={}",
            spellInfo->Id == kIngvarDarkSmashHeroicSpell ? "dark_" : "",
            uint32(targetInfo.missCondition), uint32(targetInfo.reflectResult), targetInfo.effectMask,
            targetUnit ? Acore::StringFormat("{:.2f}", caster->GetDistance2d(targetUnit)) : "unknown",
            targetUnit && caster->HasInArc(kIngvarSmashConeRadians, targetUnit),
            targetUnit && caster->isInBack(targetUnit), targetUnit && targetUnit->isMoving());
        bus.Push(target);
    }
}

void RaidTestSpellScript::OnSpellCastCancel(Spell* spell, Unit* caster,
                                           SpellInfo const* spellInfo, bool bySelf)
{
    CombatEventBus& bus = CombatEventBus::instance();
    if (!bus.IsActive())
        return;
    ObjectGuid const target = spell->m_targets.GetUnitTargetGUID();
    // State 事件不经成员过滤，必须在 hook 处限制到本 attempt。
    if ((!caster || !bus.IsMember(caster->GetGUID())) && !bus.IsMember(target))
        return;
    CombatEvent e;
    e.type = CombatEventType::State;
    if (caster)
        e.source = caster->GetGUID();
    e.target = target;
    e.spellId = spellInfo->Id;
    e.detail = Acore::StringFormat("cast_cancel:by_self={} cast_ms={} remaining_ms={}",
        bySelf, spell->GetCastTime(), spell->GetCastTimeRemaining());
    bus.Push(e);
}

// 伤害 + 死亡采集：UnitScript 全局钩子。
//  - OnDamage：Unit::DealDamage 的统一漏斗（melee/spell/DOT 全覆盖），
//    该 hook 不携带 spellId（DealDamage 的 spellProto 只在函数作用域内）；
//    spell_id 由同一调用链里先触发的 ModifyPeriodicDamageAurasTick /
//    ModifySpellDamageTaken / ModifyMeleeDamage 记下的提示补上（近战为 0）。
//  - OnUnitDeath：任意单位死亡（含 bot 与 boss）。本 fork 的 AllCreatureScript
//    **没有** OnCreatureDeath 钩子（AllCreatureScript.h 仅有 OnAllCreatureUpdate /
//    OnCreatureSelectLevel 等），故死亡走 UnitScript 全局死亡钩子 —— 覆盖面更广
//    且同样不绑定 entry（偏离 brief「AllCreatureScript 捕获生物死亡」的说明）。
RaidTestUnitScript::RaidTestUnitScript()
    : UnitScript("RaidTestUnitScript", true, { UNITHOOK_ON_HEAL, UNITHOOK_ON_DAMAGE, UNITHOOK_ON_UNIT_DEATH,
        UNITHOOK_ON_UNIT_ENTER_EVADE_MODE, UNITHOOK_ON_UNIT_ENTER_COMBAT, UNITHOOK_MODIFY_PERIODIC_DAMAGE_AURAS_TICK, UNITHOOK_MODIFY_SPELL_DAMAGE_TAKEN, UNITHOOK_MODIFY_MELEE_DAMAGE })
{
}

void RaidTestUnitScript::OnHeal(Unit* healer, Unit* receiver, uint32& gain)
{
    CombatEventBus& bus = CombatEventBus::instance();
    if (!bus.IsActive() || !healer || !receiver || !gain)
        return;

    if (!bus.IsMember(healer->GetGUID()) && !bus.IsMember(receiver->GetGUID()))
        return;

    // Unit::HealBySpell invokes this after ModifyHealth, so value is the actual
    // health restored rather than an attempted or overhealing amount.
    CombatEvent e;
    e.type = CombatEventType::State;
    e.source = healer->GetGUID();
    e.target = receiver->GetGUID();
    if (healer->IsCreature())
        e.actorEntry = healer->GetEntry();
    e.value = int32(std::min<uint32>(gain, static_cast<uint32>(INT32_MAX)));
    // 记录施法者当刻的力量池：治疗空档要能区分「没资源」与「选错目标」。
    Powers const healerPowerType = healer->getPowerType();
    e.detail = Acore::StringFormat(
        "heal:receiver_hp={} receiver_max_hp={} healer_power={}/{} healer_power_type={}",
        receiver->GetHealth(), receiver->GetMaxHealth(), healer->GetPower(healerPowerType),
        healer->GetMaxPower(healerPowerType), static_cast<uint32>(healerPowerType));
    bus.RecordHeal(receiver->GetGUID());
    bus.Push(e);
}

void RaidTestUnitScript::ModifyPeriodicDamageAurasTick(Unit* target, Unit* attacker, uint32& /*damage*/,
    SpellInfo const* spellInfo)
{
    NoteDamageSpell(attacker, target, spellInfo ? spellInfo->Id : 0);
}

void RaidTestUnitScript::ModifySpellDamageTaken(Unit* target, Unit* attacker, int32& /*damage*/, SpellInfo const* spellInfo)
{
    NoteDamageSpell(attacker, target, spellInfo ? spellInfo->Id : 0);
}

void RaidTestUnitScript::ModifyMeleeDamage(Unit* target, Unit* attacker, uint32& /*damage*/)
{
    NoteDamageSpell(attacker, target, 0);
}

uint32 RaidTestUnitScript::DealDamage(Unit* attacker, Unit* victim, uint32 damage, DamageEffectType /*damagetype*/)
{
    if (CombatEventBus::instance().IsActive() && IsTrainingDummy(victim))
        sDummyRawDamage = { attacker ? attacker->GetGUID() : ObjectGuid::Empty, victim->GetGUID(), damage };
    return damage;
}

void RaidTestUnitScript::OnDamage(Unit* attacker, Unit* victim, uint32& damage)
{
    CombatEventBus& bus = CombatEventBus::instance();

    if (!bus.IsActive())
    {
        sDamageSpellHints.clear();
        return;
    }

    CombatEvent e;
    e.type = CombatEventType::Damage;
    if (attacker)
    {
        e.source = attacker->GetGUID();
        if (attacker->IsCreature())
            e.actorEntry = attacker->GetEntry();
    }
    if (victim)
        e.target = victim->GetGUID();

    // value（伤害量）是关键；uint32 超 int32 上限时截断到 INT32_MAX 防溢出。训练木桩记它改零前的原始伤害。
    uint32 recorded = damage;
    if (victim && sDummyRawDamage.victim == victim->GetGUID() &&
        sDummyRawDamage.attacker == (attacker ? attacker->GetGUID() : ObjectGuid::Empty))
    {
        recorded = sDummyRawDamage.damage;
        sDummyRawDamage = {};
    }
    e.value = int32(std::min<uint32>(recorded, static_cast<uint32>(INT32_MAX)));
    e.spellId = TakeDamageSpell(attacker, victim);
    e.detail = CreatureOriginDetail(attacker);
    if (ShouldTraceTribunalCleave(attacker, e.spellId))
        LOG_TRACE("raidtest.tribunalcleave",
                  "tribunal-cleave-damage app_ms={} attempt={} amount={} "
                  "guard=[{}] victim=[{}]",
                  getMSTime(), bus.AttemptId(), recorded, TribunalCleaveGeometry(attacker, attacker),
                  TribunalCleaveGeometry(attacker, victim));
    if (attacker && attacker->IsCreature() && attacker->GetEntry() == kSearingGazeTriggerEntry && victim)
    {
        e.detail += Acore::StringFormat(" gaze_tick:ms={} trigger_pos={:.2f},{:.2f},{:.2f} target_dist={:.2f} "
            "target_moving={} target_pos={:.2f},{:.2f},{:.2f}", getMSTime(), attacker->GetPositionX(),
            attacker->GetPositionY(), attacker->GetPositionZ(), attacker->GetDistance2d(victim), victim->isMoving(),
            victim->GetPositionX(), victim->GetPositionY(), victim->GetPositionZ());
        if (victim->GetMapId() == MAP_HALLS_OF_STONE && bus.IsMember(victim->GetGUID()) &&
            sLog->ShouldLog("raidtest.tribunalgaze", LOG_LEVEL_TRACE))
        {
            Spell* cast = victim->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            Spell* channel = victim->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
            auto const* spline = victim->movespline;
            auto const end = spline ? spline->FinalDestination() : G3D::Vector3();
            LOG_TRACE("raidtest.tribunalgaze",
                      "tribunal-gaze-tick app_ms={} attempt={} gaze={} target={} damage={} "
                      "target_pos={:.3f},{:.3f},{:.3f} distance2d={:.3f} moving={} generator={} "
                      "cast={} cast_left_ms={} channel={} channel_left_ms={} cast_blocks_move={} "
                      "spline={} spline_initialized={} spline_finalized={} spline_end={:.3f},{:.3f},{:.3f} "
                      "spline_left_ms={}",
                      getMSTime(), bus.AttemptId(), attacker->GetGUID().ToString(), victim->GetGUID().ToString(),
                      recorded, victim->GetPositionX(), victim->GetPositionY(), victim->GetPositionZ(),
                      attacker->GetExactDist2d(victim), victim->isMoving(),
                      uint32(victim->GetMotionMaster()->GetCurrentMovementGeneratorType()),
                      cast ? cast->m_spellInfo->Id : 0, cast ? cast->GetCastTimeRemaining() : 0,
                      channel ? channel->m_spellInfo->Id : 0, channel ? channel->GetCastTimeRemaining() : 0,
                      victim->IsMovementPreventedByCasting(), spline ? spline->GetId() : 0,
                      spline && spline->Initialized(), !spline || spline->Finalized(), end.x, end.y, end.z,
                      spline && spline->Initialized() ? spline->timeElapsed() : 0);
        }
    }
    bus.Push(e);

}

void RaidTestCreatureScript::OnCreatureAddWorld(Creature* creature)
{
    CombatEventBus& bus = CombatEventBus::instance();
    if (!bus.IsActive() || !creature)
        return;

    uint32 const entry = creature->GetEntry();
    if (entry != kSearingGazeTriggerEntry && entry != kTribunalProtectorEntry && entry != kTribunalStormcallerEntry &&
        entry != kTribunalCustodianEntry)
        return;

    CombatEvent e;
    e.type = CombatEventType::State;
    e.source = creature->GetGUID();
    e.actorEntry = entry;
    e.value = static_cast<int32>(creature->GetMapId());
    e.detail = entry == kSearingGazeTriggerEntry
        ? Acore::StringFormat("gaze_spawn:ms={} trigger_pos={:.2f},{:.2f},{:.2f} summoner={}", getMSTime(),
            creature->GetPositionX(), creature->GetPositionY(), creature->GetPositionZ(), creature->GetSummonerGUID().ToString())
        : Acore::StringFormat("tribunal_add_spawn:pos={:.2f},{:.2f},{:.2f} summoner={}", creature->GetPositionX(),
            creature->GetPositionY(), creature->GetPositionZ(), creature->GetSummonerGUID().ToString());
    bus.Push(e);
}

void RaidTestUnitScript::OnUnitDeath(Unit* unit, Unit* killer)
{
    CombatEventBus& bus = CombatEventBus::instance();
    if (!bus.IsActive())
        return;

    CombatEvent e;
    e.type = CombatEventType::Death;
    if (unit)
    {
        e.source = unit->GetGUID();
        if (unit->IsCreature())
            e.actorEntry = unit->GetEntry();
    }
    if (killer)
        e.target = killer->GetGUID();

    if (unit && unit->IsPlayer())
        sPlayerUnitDeathAt[unit->GetGUID()] = getMSTime();

    // 前置清怪的角色死亡不能只记录「谁杀了谁」：run681/682 的所有作废都是
    // 29819 -> 盗贼，但仅凭死亡事件分不清是站位被 Lancer 追上、当前目标错误，
    // 还是 Retaliation 的正常反伤累积。只记录死亡瞬间的既有状态，不改变行动。
    e.detail = CreatureOriginDetail(unit);
    if (unit && unit->IsPlayer())
    {
        Unit* const victimTarget = unit->GetVictim();
        Unit* const killerTarget = killer ? killer->GetVictim() : nullptr;
        e.detail = fmt::format("death_snapshot:unit_pos={:.2f},{:.2f},{:.2f} unit_target={} unit_move={} "
            "killer_pos={:.2f},{:.2f},{:.2f} killer_target={}",
            unit->GetPositionX(), unit->GetPositionY(), unit->GetPositionZ(),
            victimTarget ? victimTarget->GetGUID().ToString() : "none",
            unit->GetMotionMaster() ? uint32(unit->GetMotionMaster()->GetCurrentMovementGeneratorType()) : 0,
            killer ? killer->GetPositionX() : 0.0f, killer ? killer->GetPositionY() : 0.0f,
            killer ? killer->GetPositionZ() : 0.0f,
            killerTarget ? killerTarget->GetGUID().ToString() : "none");
    }
    bus.Push(e);

    if (unit && unit->IsCreature() && (unit->GetEntry() == kTribunalProtectorEntry ||
        unit->GetEntry() == kTribunalStormcallerEntry || unit->GetEntry() == kTribunalCustodianEntry))
    {
        CombatEvent lifecycle;
        lifecycle.type = CombatEventType::State;
        lifecycle.source = unit->GetGUID();
        if (killer)
            lifecycle.target = killer->GetGUID();
        lifecycle.actorEntry = unit->GetEntry();
        lifecycle.value = static_cast<int32>(unit->GetMapId());
        lifecycle.detail = "tribunal_add_death";
        bus.Push(lifecycle);
    }
}

// 克里克希尔门厅的整组重置由任一守望者/小怪 evade 串联到 boss 引起，死亡事件看不到
// 是谁、因何先 evade。只记录与本次 roster 同一副本地图的生物 evade（阵亡 bot 回到大陆墓地时不算）：原因码（CreatureAI::EvadeReason，
// 0=无仇恨 1=边界 2=前置未完成 3=无路径 4=其他）、位置、离出生点距离、最近成员距离与仍在战斗的成员数。
// 串联时内层（boss）的钩子先于外层触发，原因码非 4 的那一条才是源头。
void RaidTestUnitScript::OnUnitEnterEvadeMode(Unit* unit, uint8 evadeReason)
{
    CombatEventBus& bus = CombatEventBus::instance();
    if (!bus.IsActive() || !unit || !unit->IsCreature() || !unit->IsInWorld() || !unit->GetMap()->IsDungeon())
        return;

    float nearest = -1.0f;
    uint32 membersOnMap = 0;
    uint32 membersInCombat = 0;
    for (auto const& ref : unit->GetMap()->GetPlayers())
    {
        Player* const player = ref.GetSource();
        if (!player || !bus.IsMember(player->GetGUID()))
            continue;
        ++membersOnMap;
        if (player->IsInCombat())
            ++membersInCombat;
        float const d = unit->GetDistance(player);
        if (nearest < 0.0f || d < nearest)
            nearest = d;
    }
    if (!membersOnMap)
        return;

    Creature const* const creature = unit->ToCreature();
    float hx = 0.0f, hy = 0.0f, hz = 0.0f, ho = 0.0f;
    creature->GetHomePosition(hx, hy, hz, ho);

    // 串联 evade 的源头会被发起者随后下线（阿努巴拉克 SummonedCreatureEvade → 复位 → summons.DespawnAll），
    // 它自己的钩子来不及触发。发起者此刻已带 UNIT_STATE_EVADE：把 150 码内其他正在 evade 的生物一并记下。
    std::string coEvading;
    if (evadeReason == CreatureAI::EVADE_REASON_OTHER)
    {
        std::list<Unit*> nearby;
        Acore::AnyUnitInObjectRangeCheck check(unit, 150.0f);
        Acore::UnitListSearcher<Acore::AnyUnitInObjectRangeCheck> searcher(unit, nearby, check);
        Cell::VisitObjects(unit, searcher, 150.0f);
        uint32 listed = 0;
        for (Unit* other : nearby)
        {
            Creature* const c = other ? other->ToCreature() : nullptr;
            if (!c || c == unit || !c->IsInEvadeMode() || c->GetCharmerOrOwnerGUID().IsPlayer() || ++listed > 6)
                continue;
            coEvading += fmt::format(" co_evade=[{} {:.1f},{:.1f},{:.1f} unreachable={} combat={}]", c->GetEntry(),
                c->GetPositionX(), c->GetPositionY(), c->GetPositionZ(), c->CanNotReachTarget(), c->IsInCombat());
        }
    }

    CombatEvent e;
    e.type = CombatEventType::State;
    e.source = unit->GetGUID();
    e.actorEntry = unit->GetEntry();
    e.value = evadeReason;
    e.detail = fmt::format("creature_evade:reason={} pos={:.2f},{:.2f},{:.2f} home_dist={:.2f} "
        "nearest_member={:.2f} members_in_combat={}/{} {}{}",
        uint32(evadeReason), unit->GetPositionX(), unit->GetPositionY(), unit->GetPositionZ(),
        unit->GetExactDist(hx, hy, hz), nearest, membersInCombat, membersOnMap, CreatureOriginDetail(unit), coEvading);
    bus.Push(e);
}

// 与 evade 配对：记录副本里（非玩家宠物）生物进入战斗的瞬间和首个交战对象（Creature::AtEngage）。
// 克里克希尔的 boss 不会因为玩家靠近而开怪（MoveInLineOfSight 被脚本覆盖），run950 却在
// 全员脱战时 evade、带下三组守望者；需要知道它是被谁、在什么距离拉进战斗的。只观察。
void RaidTestUnitScript::OnUnitEnterCombat(Unit* unit, Unit* victim)
{
    CombatEventBus& bus = CombatEventBus::instance();
    if (!bus.IsActive() || !unit || !unit->IsCreature() || !unit->IsInWorld() || !unit->GetMap()->IsDungeon() ||
        unit->GetCharmerOrOwnerGUID().IsPlayer())
        return;

    float nearest = -1.0f;
    uint32 membersOnMap = 0;
    for (auto const& ref : unit->GetMap()->GetPlayers())
    {
        Player* const player = ref.GetSource();
        if (!player || !bus.IsMember(player->GetGUID()))
            continue;
        ++membersOnMap;
        float const d = unit->GetDistance(player);
        if (nearest < 0.0f || d < nearest)
            nearest = d;
    }
    if (!membersOnMap)
        return;

    CombatEvent e;
    e.type = CombatEventType::State;
    e.source = unit->GetGUID();
    if (victim)
        e.target = victim->GetGUID();
    e.actorEntry = unit->GetEntry();
    e.detail = fmt::format("creature_engage:victim={} victim_entry={} victim_member={} victim_dist={:.2f} "
        "pos={:.2f},{:.2f},{:.2f} nearest_member={:.2f} {}",
        victim ? victim->GetName() : "none", victim && victim->IsCreature() ? victim->GetEntry() : 0,
        victim && bus.IsMember(victim->GetCharmerOrOwnerOrOwnGUID()), victim ? unit->GetDistance(victim) : -1.0f,
        unit->GetPositionX(), unit->GetPositionY(), unit->GetPositionZ(), nearest, CreatureOriginDetail(unit));
    bus.Push(e);

    if (unit->GetMapId() != MAP_HALLS_OF_STONE || !sLog->ShouldLog("raidtest.krystallus", LOG_LEVEL_TRACE))
        return;

    if (unit->GetEntry() == kKrystallusEntry)
        LOG_TRACE("raidtest.krystallus", "krystallus-boss-engage app_ms={} attempt={} instance={} boss={}", getMSTime(),
            bus.AttemptId(), unit->GetInstanceId(), unit->GetGUID().GetCounter());

    if (unit->GetEntry() == kDarkRuneControllerEntry || unit->GetEntry() == kCrystallineShardlingEntry ||
        unit->GetEntry() == kErodedShardlingEntry)
        if (Player* healer = victim ? victim->ToPlayer() : nullptr;
            healer && bus.IsMember(healer->GetGUID()) && PlayerbotAI::IsHeal(healer))
            TraceKrystallusAddEngage(bus, unit, healer);
}

// 玩家的每次死亡最终都经过 Player::KillPlayer → OnPlayerJustDied（正常击杀在下一次 Player::Update，
// 掉出地图下界等则直接调用）。环境/坠落致死不一定经过 OnUnitDeath：闪电大厅沃尔坎下层准备点 bot
// 落地即死却没有任何死亡事件（run1057–1060，BACKLOG 13）。这里兜底：同一玩家 2 秒内已由 OnUnitDeath
// 记过则跳过，否则补一条死亡事件并注明来源与位置。只观察。
class RaidTestPlayerDeathScript : public PlayerScript
{
public:
    RaidTestPlayerDeathScript() : PlayerScript("RaidTestPlayerDeathScript", { PLAYERHOOK_ON_PLAYER_JUST_DIED, PLAYERHOOK_ON_BEFORE_TELEPORT }) { }

    void OnPlayerJustDied(Player* player) override
    {
        CombatEventBus& bus = CombatEventBus::instance();
        if (!bus.IsActive() || !player || !bus.IsMember(player->GetGUID()))
            return;
        auto it = sPlayerUnitDeathAt.find(player->GetGUID());
        if (it != sPlayerUnitDeathAt.end() && getMSTimeDiff(it->second, getMSTime()) <= 2000)
            return;

        CombatEvent e;
        e.type = CombatEventType::Death;
        e.source = player->GetGUID();
        e.detail = fmt::format("death_snapshot:via=player_just_died out_of_bounds={} unit_pos={:.2f},{:.2f},{:.2f} map={}",
            player->HasPlayerFlag(PLAYER_FLAGS_IS_OUT_OF_BOUNDS), player->GetPositionX(), player->GetPositionY(),
            player->GetPositionZ(), player->GetMapId());
        bus.Push(e);
        LOG_INFO("raidtest", "CombatEventBus: {} died without a unit-death hook ({})", player->GetName(), e.detail);
    }

    // Read-only: every teleport of an attempt member, with where it goes. All five bots of a Drak'Tharon Keep run were
    // world-ported at once mid-route (LOGINEFFECT 836 on each, my-mac run100076 at 435 s, run100019 at 439 s) and the
    // attempt was scored a wipe; nothing in the logs said who sent them where.
    bool OnPlayerBeforeTeleport(Player* player, uint32 mapid, float x, float y, float z, float /*orientation*/,
                                uint32 options, Unit* target) override
    {
        CombatEventBus& bus = CombatEventBus::instance();
        if (!bus.IsActive() || !player || !bus.IsMember(player->GetGUID()))
            return true;

        CombatEvent e;
        e.type = CombatEventType::State;
        e.source = player->GetGUID();
        e.value = int32(mapid);
        e.detail = fmt::format("teleport:to_map={} to=({:.1f},{:.1f},{:.1f}) from_map={} from=({:.1f},{:.1f},{:.1f}) "
            "options={} target={} alive={}", mapid, x, y, z, player->GetMapId(), player->GetPositionX(),
            player->GetPositionY(), player->GetPositionZ(), options, target ? target->GetName() : "none",
            player->IsAlive());
        bus.Push(e);
        if (mapid != player->GetMapId())
            LOG_INFO("raidtest", "CombatEventBus: {} {}", player->GetName(), e.detail);
        return true;
    }
};

// 由 AddRaidTestScripts 调用一次；ScriptRegistry 接管 new 出的对象生命周期。
void RegisterRaidTestCombatHooks()
{
    new RaidTestSpellScript();
    new RaidTestUnitScript();
    new RaidTestCreatureScript();
    new RaidTestPlayerDeathScript();
}
