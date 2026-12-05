#ifndef PLAYERBOTS_RAIDTEST_ATTEMPT_OBSERVER_H
#define PLAYERBOTS_RAIDTEST_ATTEMPT_OBSERVER_H

#include "RunContext.h"
#include <unordered_map>
#include <unordered_set>

class Player;
class Unit;

// 每 tick 战斗判定（design §10 / brief Task 7 Step 2）：boss 血 0=kill /
// 全员死亡=wipe / 超时=timeout / 战前卡壳=aborted。
//
// 三次采样守卫：终态条件需连续 kSampleConfirmTicks 个世界 tick 成立才提交，
// 避免瞬时状态误判。判定优先级 Kill > Wipe > Timeout > Aborted：
//   - boss 血读到 0 **且** CombatEventBus 已确认 boss 死亡事件（BossDeathSeen）
//     → Kill；单凭 boss 指针消失（evade/reset/瞬时失效）不得判 kill；
//   - 全团 isDead() → Wipe；
//   - attemptElapsed >= attemptTimeoutMs → Timeout；
//   - boss 仍在场但脱离战斗、且全团仍存活（无人阵亡，pull 未落地 / 战前卡壳）
//     → Aborted。B2-6：有人阵亡后 boss 脱战不再判 aborted（战斗已实质发生），
//     终态让给 wipe/timeout。
// 观察期间对 boss 血量逐 tick 采样：更新 RunContext::bossHpMin，并每秒向
// CombatEventBus 推送一条 BossHp 事件 —— Task 7 是 BossHp 事件的唯一生产方。
// B2-3 起，每 kPositionSampleMs 再推一组 State(pos:x,y,z) 事件（全队 + boss），
// 供站位机制（Loatheb 等 tank/range 分位）的数据化验证。
//
// 线程模型：Tick 只在世界线程调用（由 AttemptRunner 从 RaidTestOrchestrator::
// Update 驱动）；CombatEventBus::Push 的 debug 线程断言由此天然满足。
class AttemptObserver
{
public:
    void Reset();

    // 判定一次 attempt 的当前状态。返回 Ongoing 表示战斗未结束；非 Ongoing
    // 表示判定已提交（此处只读采样；落库/事件流收尾由上层负责）。
    // diff：距上一世界 tick 的毫秒（累计到 RunContext::attemptElapsedMs）。
    AttemptResult Tick(RunContext& ctx, uint32 diff);

    // 只读 1 Hz 采样（不判定）：Tick 内部调用；清前置怪/恢复阶段由 AttemptRunner 直接调用。
    void SampleState(RunContext& ctx);
    // Rows for auras that appeared, changed stacks, were refreshed or went away on this unit since the last
    // 1 s sample (state, spell_id=aura, value=stacks, target=caster, detail aura:on/aura:off).
    void SampleAuras(Unit* unit, uint32 elapsedMs);
    // Rows for spell cooldowns that started on this member since the last sample (detail cd:).
    void SampleCooldowns(Player* member);

private:
    struct IngvarAxeMemberState
    {
        ObjectGuid axeGuid;
        bool withinTwenty{false};
        bool withinSeven{false};
        bool withinOne{false};
    };

    // 重寻址当前 boss（防跨 tick 悬垂指针；boss 被移除时返回空，交由判定处理）。
    static void ResolveBoss(RunContext& ctx);

    // 位置采样间隔（ms）：B2-3 新增——每 N ms 记录一次 bot/boss 坐标到 raidtest_events
    static constexpr uint32 kPositionSampleMs = 1000;

    uint32 _killSamples = 0;
    uint32 _wipeSamples = 0;
    uint32 _wipeGoneSamples = 0;
    // 「全员在一小段窗口内相继阵亡」的连续采样数：playerbots 的 bot 死后约 2 秒即复活，
    // all_of(isDead) 抓不到真团灭，改用死亡时间窗（见 Tick 内注释）。
    uint32 _wipeClusterSamples = 0;
    uint32 _surrenderSamples = 0;
    uint32 _timeoutSamples = 0;
    uint32 _abortSamples = 0;
    // 「有人阵亡 + boss 已脱战回满血 + 残存者也脱战」的连续采样数：这一局已经结束，
    // 不必空等超时（本会话 5 次 timeout 每次白跑约 200 秒）。
    uint32 _encounterResetSamples = 0;
    // 脚本事件（护送者即 ctx.boss、不会进战斗）版本：有人阵亡且残存者持续脱战的起点
    // （attemptElapsedMs 口径，0 = 未处于该状态）。
    uint32 _scriptedStallSinceMs = 0;
    uint32 _lastPositionSampleMs{0};    // 上次位置采样时刻（attemptElapsedMs 口径）
    uint32 _lastTankSampleMs{0};
    uint32 _lastIngvarSmashSampleMs{0};
    bool _ingvarSmashWindowObserved{false};
    bool _moorabiUnreachableObserved{false};
    std::unordered_set<ObjectGuid> _ingvarOverlappingMembers;
    std::unordered_set<ObjectGuid> _ingvarObservedAxes;
    std::unordered_map<ObjectGuid, float> _lastSampleZ;   // fall detection: previous 1 s sample height per bot
    uint32 _lastBossHpSampleMs = 0;                       // BossHp rows: once a second
    std::unordered_set<ObjectGuid> _sampledUnits;          // unit sampling: alive in the previous 1 s sample
    std::unordered_map<ObjectGuid, std::unordered_map<uint32, std::pair<uint8, uint32>>> _auraState;  // unit -> aura -> stacks, end ms
    std::unordered_map<ObjectGuid, std::unordered_map<uint32, uint32>> _cooldownEnds;  // member -> spell -> getMSTime() end
    std::unordered_map<ObjectGuid, IngvarAxeMemberState> _ingvarAxeMemberStates;
    std::unordered_map<uint64, std::string> _tankStrategies;
    std::unordered_map<uint64, std::string> _tankActions;
    std::unordered_map<uint64, std::string> _healerStrategies;
    std::unordered_map<uint64, std::string> _healerActions;
    uint32 _lastHealerSampleMs = 0;
    uint32 _lastThreatSampleMs = 0;
    uint32 _lastCurseSampleMs = 0;
};

#endif
