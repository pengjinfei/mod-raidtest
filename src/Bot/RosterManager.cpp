#include "RosterManager.h"
#include "DatabaseEnv.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "QueryResult.h"
#include "RaidTestConfig.h"
#include "StringFormat.h"
#include <algorithm>
#include <chrono>
#include <string>
#include <thread>

namespace
{
// A mapping whose character is gone (a slot rolled back after its row was written, toc-1208a realm 4) would
// be taken as ensured and the run would fail at login: drop it so the slot is created again.
bool DropStaleMapping(std::string const& scenarioKey, uint8 slotIndex)
{
    QueryResult result = CharacterDatabase.Query(Acore::StringFormat(
        "SELECT a.character_guid, c.guid FROM raidtest_accounts a "
        "LEFT JOIN characters c ON c.guid = a.character_guid "
        "WHERE a.scenario_key = '{}' AND a.slot = {}",
        scenarioKey, uint32(slotIndex)));
    if (!result || !result->Fetch()[1].IsNull())
        return false;

    LOG_WARN("raidtest", "RosterManager: scenario '{}' slot {} maps to missing character guid={} - "
        "dropping the mapping and creating the slot again", scenarioKey, uint32(slotIndex),
        result->Fetch()[0].Get<uint32>());
    CharacterDatabase.DirectExecute(Acore::StringFormat(
        "DELETE FROM raidtest_accounts WHERE scenario_key = '{}' AND slot = {}",
        scenarioKey, uint32(slotIndex)));
    return true;
}
}

std::string RosterManager::MakeScenarioPrefix(std::string const& scenarioKey)
{
    // MakeCharacterName keeps only the first six letters of this value.  Prefixing it
    // with RaidTest.AccountPrefix made every scenario start with "raidte", so after
    // six scenarios had used a slot's fallback suffixes, a new scenario could not
    // create a character despite having an empty raidtest_accounts mapping.  Accounts
    // still use AccountPrefix in RosterBuilder; this value is only the per-scenario
    // character-name namespace.
    uint32 hash = 2166136261u;
    for (unsigned char c : scenarioKey)
    {
        hash ^= c;
        hash *= 16777619u;
    }

    std::string prefix(6, 'a');
    for (size_t i = prefix.size(); i > 0; --i)
    {
        prefix[i - 1] = static_cast<char>('a' + hash % 26);
        hash /= 26;
    }
    return prefix;
}

bool RosterManager::HasMapping(std::string const& scenarioKey, uint8 slotIndex)
{
    // raidtest_accounts 为模块自有表，核心无对应 prepared statement（与 mod-playerbots
    // 对自有表使用原始 SQL 的惯例一致）；key/槽位均为模块受控值。
    QueryResult result = CharacterDatabase.Query(Acore::StringFormat(
        "SELECT character_guid FROM raidtest_accounts "
        "WHERE scenario_key = '{}' AND slot = {}",
        scenarioKey, uint32(slotIndex)));
    return result != nullptr;
}

bool RosterManager::InsertMapping(std::string const& scenarioKey, uint8 slotIndex,
                                  CreatedChar const& created, RosterSlot const& slot)
{
    uint8 cls = RosterBuilder::GetClassId(slot.charClass);
    if (!cls)
    {
        LOG_ERROR("raidtest", "RosterManager: cannot derive class id for '{}'", slot.charClass);
        return false;
    }

    // Synchronous: an async Execute followed by waiting for QueueSize()==0 is no commit barrier (the queue
    // empties when the worker takes the statement, before it commits). The check below read too early, the
    // character was rolled back and the row landed anyway (toc-1208a realm 4). Verify still catches a
    // statement that failed.
    CharacterDatabase.DirectExecute(Acore::StringFormat(
        "INSERT INTO raidtest_accounts (scenario_key, slot, account_id, character_guid, class, role) "
        "VALUES ('{}', {}, {}, {}, {}, '{}')",
        scenarioKey, uint32(slotIndex), created.accountId, created.guid.GetCounter(),
        uint32(cls), slot.role));

    QueryResult verify = CharacterDatabase.Query(Acore::StringFormat(
        "SELECT 1 FROM raidtest_accounts "
        "WHERE scenario_key = '{}' AND slot = {} AND character_guid = {} LIMIT 1",
        scenarioKey, uint32(slotIndex), created.guid.GetCounter()));
    if (!verify)
    {
        LOG_ERROR("raidtest", "RosterManager: INSERT into raidtest_accounts for scenario '{}' slot {} "
            "did not persist (character_guid={}) - will roll back", scenarioKey, uint32(slotIndex),
            created.guid.GetCounter());
        return false;
    }

    return true;
}

bool RosterManager::EnsureRoster(std::string const& scenarioKey,
                                 RosterBlueprint const& blueprint, uint8 partySize,
                                 bool forceRecreate, GearProfile gearProfile)
{
    // 兜底配装档位注入（场景数据驱动；ApplyGear 的缺槽工厂兜底按此档位选品）。
    _builder.SetGearProfile(gearProfile);

    uint8 const slotsToEnsure = std::min<uint8>(partySize, blueprint.Size());
    if (slotsToEnsure == 0)
    {
        LOG_ERROR("raidtest", "RosterManager: nothing to ensure for scenario '{}' (partySize={}, "
            "blueprint slots={})", scenarioKey, uint32(partySize), uint32(blueprint.Size()));
        return false;
    }

    std::string const prefix = MakeScenarioPrefix(scenarioKey);

    for (uint8 i = 0; i < slotsToEnsure; ++i)
    {
        // 槽位键 = 蓝图向量位置 i（controller 决策：与段内 N 无关）
        bool const mapped = HasMapping(scenarioKey, i) && !DropStaleMapping(scenarioKey, i);
        if (mapped && !forceRecreate)
            continue;

        if (mapped)   // forceRecreate：删旧（映射行 + 角色），再走下方重建分支
        {
            LOG_INFO("raidtest", "RosterManager: force-recreate slot {} for scenario '{}'",
                uint32(i), scenarioKey);
            if (!DeleteSlotMapping(scenarioKey, i))
            {
                LOG_ERROR("raidtest", "RosterManager: force-recreate failed for scenario '{}' "
                    "slot {} - keep existing slot(s) as-is", scenarioKey, uint32(i));
                return false;
            }
        }

        RosterSlot slot = blueprint.Slots()[i];  // 拷贝后固定槽位键，避免段号与向量位错位
        slot.slot = i;

        CreatedChar created = _builder.CreateCharacter(slot, prefix);
        if (created.guid.IsEmpty())
        {
            LOG_ERROR("raidtest", "RosterManager: failed to ensure slot {} for scenario '{}' - "
                "keeping already ensured slot(s)", uint32(i), scenarioKey);
            return false;
        }

        if (!InsertMapping(scenarioKey, i, created, slot))
        {
            LOG_ERROR("raidtest", "RosterManager: failed to write mapping for scenario '{}' slot {} - "
                "rolling back this slot's character/account, keeping already ensured slot(s)",
                scenarioKey, uint32(i));
            RosterBuilder::DeleteCreatedCharacter(created);
            return false;
        }

        LOG_INFO("raidtest", "RosterManager: ensured scenario '{}' slot {} -> "
            "account={} guid={}", scenarioKey, uint32(i), created.accountId, created.guid.ToString());
    }

    LOG_INFO("raidtest", "RosterManager: roster up to date for scenario '{}' ({} slot(s){})",
        scenarioKey, uint32(slotsToEnsure), forceRecreate ? ", force-recreate" : "");
    return true;
}

bool RosterManager::DeleteSlotMapping(std::string const& scenarioKey, uint8 slotIndex)
{
    QueryResult result = CharacterDatabase.Query(Acore::StringFormat(
        "SELECT account_id, character_guid FROM raidtest_accounts "
        "WHERE scenario_key = '{}' AND slot = {}",
        scenarioKey, uint32(slotIndex)));
    if (!result)
    {
        LOG_ERROR("raidtest", "RosterManager: force-recreate slot {} - no mapping row to delete",
            uint32(slotIndex));
        return false;
    }

    Field* fields = result->Fetch();
    uint32 const accountId = fields[0].Get<uint32>();
    ObjectGuid const guid = ObjectGuid::Create<HighGuid::Player>(fields[1].Get<uint32>());

    // 删在线角色会破坏 Live Player 状态（core 删除流程按离线设计）；检测到角色
    // 在线即拒绝该槽位，调用方中止 ensure（StartRun 失败），保留既有数据不动。
    if (Player* online = ObjectAccessor::FindPlayer(guid))
    {
        LOG_ERROR("raidtest", "RosterManager: force-recreate slot {} - character {} is currently "
            "online; log out raidtest bots first (restart worldserver) and retry",
            uint32(slotIndex), online->GetName());
        return false;
    }

    // 删除角色（完整删除链 + 角色缓存），账号保留（CreateCharacter 按名复用）。
    // DeleteCreatedCharacter 的 accountCreated=false 分支即「删角色、留账号」。
    RosterBuilder::DeleteCreatedCharacter({ accountId, guid, false });

    // 删映射行；等待角色删除落库后再删，避免 FK/缓存时序问题。
    while (CharacterDatabase.QueueSize())
        std::this_thread::sleep_for(std::chrono::seconds(1));
    CharacterDatabase.DirectExecute(Acore::StringFormat(
        "DELETE FROM raidtest_accounts WHERE scenario_key = '{}' AND slot = {}",
        scenarioKey, uint32(slotIndex)));

    LOG_WARN("raidtest", "RosterManager: force-recreate slot {} for '{}' - deleted character {}",
        uint32(slotIndex), scenarioKey, guid.ToString());
    return true;
}

std::vector<ObjectGuid> RosterManager::GetSlotGuids(std::string const& scenarioKey, uint8 expected)
{
    std::vector<ObjectGuid> guids;

    // EnsureRoster 的 INSERT 走的是异步 Execute，刚落库的行可能在别的连接上；
    // 先排空队列保证 SELECT 能看到提交后的最新状态。
    while (CharacterDatabase.QueueSize())
        std::this_thread::sleep_for(std::chrono::seconds(1));

    // 如果调用方给了期望行数（例如紧接着的登录流程），读不全就短重试。
    uint32 const kMaxAttempts = expected ? 3u : 1u;
    for (uint32 attempt = 0; attempt < kMaxAttempts; ++attempt)
    {
        guids.clear();
        QueryResult result = CharacterDatabase.Query(Acore::StringFormat(
            "SELECT character_guid FROM raidtest_accounts "
            "WHERE scenario_key = '{}' ORDER BY slot", scenarioKey));
        if (result)
        {
            do
            {
                Field* fields = result->Fetch();
                guids.emplace_back(ObjectGuid::Create<HighGuid::Player>(fields[0].Get<uint32>()));
            } while (result->NextRow());
        }

        if (!expected || guids.size() >= expected)
            break;

        if (attempt + 1 < kMaxAttempts)
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    return guids;
}
