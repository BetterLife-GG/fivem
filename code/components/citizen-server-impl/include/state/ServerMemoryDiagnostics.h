#pragma once

#include <ServerInstanceBase.h>
#include <console/Console.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace fx
{
struct ProcessMemoryStats
{
	uint64_t rssBytes = 0;
	uint64_t vmSizeBytes = 0;
	uint64_t anonRssBytes = 0;
	uint64_t fileRssBytes = 0;
	uint64_t shmemRssBytes = 0;
	uint64_t privateBytes = 0;
	uint64_t peakRssBytes = 0;

	uint64_t memoryLimitBytes = 0;
	uint64_t cgroupUsageBytes = 0;
	uint64_t hostTotalBytes = 0;
	uint64_t hostAvailBytes = 0;
	std::string memoryLimitSource = "unknown";

	uint64_t mallocUsedBytes = 0;
	uint64_t mallocFreeBytes = 0;
	uint64_t mallocMmapBytes = 0;
	uint64_t mallocArenaBytes = 0;
	bool hasMallocStats = false;

	uint32_t threadCount = 0;
	uint32_t handleOrFdCount = 0;
};

struct OneSyncMemoryStats
{
	size_t totalEntities = 0;
	size_t deletingEntities = 0;
	size_t keepEntities = 0;
	size_t preventDeleteEntities = 0;
	size_t scriptOwnedEntities = 0;
	size_t entitiesWithStateBag = 0;
	std::map<std::string, size_t> entitiesByType;

	size_t clientCount = 0;
	size_t totalSyncedEntities = 0;
	size_t totalEntitiesToDestroy = 0;
	size_t totalPendingCreates = 0;
	size_t totalFrameStates = 0;
	size_t totalClientObjectIds = 0;

	size_t hiddenPlayers = 0;
	size_t invinciblePlayers = 0;
	size_t playerMaxVelocityEntries = 0;
	size_t speedExceededEntries = 0;

	size_t sceneCount = 0;
	size_t sceneEntityMappings = 0;
	size_t sceneParticipants = 0;
	size_t sceneSyncedClients = 0;
};

struct ResourceMemoryEntry
{
	std::string name;
	int64_t bytes = 0;
	int64_t deltaPrevBytes = 0;
	int64_t deltaBaseBytes = 0;
};

struct MemoryMappingInfo
{
	std::string header;
	uint64_t rssBytes = 0;
	uint64_t anonBytes = 0;
	uint64_t dirtyBytes = 0;
	uint64_t swapBytes = 0;
};

struct MemorySnapshot
{
	int64_t timestampMs = 0;
	ProcessMemoryStats process;
	OneSyncMemoryStats oneSync;
	int64_t totalLuaBytes = 0;
	int64_t unaccountedBytes = 0;
	bool luaTimedOut = false;
	std::vector<ResourceMemoryEntry> resources;
};

class ServerMemoryDiagnostics : public fwRefCountable, public fx::IAttached<fx::ServerInstanceBase>
{
public:
	ServerMemoryDiagnostics() = default;
	virtual ~ServerMemoryDiagnostics() = default;

	virtual void AttachToObject(fx::ServerInstanceBase* instance) override;

	MemorySnapshot CaptureSnapshot(bool allowThreadMarshal = true);
	void ResetBaseline();
	std::string SaveDiagnosticDump(const std::string& reason, const MemorySnapshot* existingSnap = nullptr, bool allowThreadMarshal = true);
	ProcessMemoryStats CollectProcessStats() const;

private:
	void CollectMemoryLimitStats(ProcessMemoryStats& stats) const;
	std::vector<ResourceMemoryEntry> CollectLuaResourceStats(int64_t& outTotalBytes, bool allowThreadMarshal, bool& outTimedOut) const;
	std::vector<MemoryMappingInfo> CollectMemoryMappings(uint64_t minRssBytes, std::string* outRollupText = nullptr) const;
	std::string BuildSnapshotJson(const MemorySnapshot& snap, size_t maxResources, const std::vector<MemoryMappingInfo>* mappings = nullptr, const std::string* reason = nullptr) const;
	void ApplyDeltas(MemorySnapshot& snapshot, bool updatePrev);

	void HandleCommand(const std::string& subcmd, const std::string& arg);
	void PrintSummary(const MemorySnapshot& snap, size_t topCount = 10) const;
	void PrintTopResources(const MemorySnapshot& snap, size_t topCount, bool sortByGrowth) const;
	void PrintOneSyncState(const MemorySnapshot& snap) const;
	void PrintMemoryMaps(size_t topCount) const;
	void WriteCsvRow(const MemorySnapshot& snap);
	void CheckAutoDump(const MemorySnapshot* optionalSnap, bool onMainThread);
	void OnMainTick();

private:
	fx::ServerInstanceBase* m_instance = nullptr;

	std::shared_ptr<ConVar<int>> m_intervalVar;
	std::shared_ptr<ConVar<std::string>> m_fileVar;
	std::shared_ptr<ConVar<bool>> m_consoleVar;
	std::shared_ptr<ConVar<int>> m_warnMbVar;

	std::shared_ptr<ConVar<int>> m_dumpPctVar;
	std::shared_ptr<ConVar<int>> m_dumpMbVar;
	std::shared_ptr<ConVar<std::string>> m_dumpDirVar;
	std::shared_ptr<ConVar<int>> m_dumpCooldownVar;

	std::shared_ptr<ConsoleCommand> m_cmd0;
	std::shared_ptr<ConsoleCommand> m_cmd1;
	std::shared_ptr<ConsoleCommand> m_cmd2;

	mutable std::mutex m_historyMutex;
	mutable std::mutex m_dumpMutex;
	bool m_hasBaseline = false;
	uint64_t m_prevRssBytes = 0;
	std::unordered_map<std::string, int64_t> m_baselineResBytes;
	std::unordered_map<std::string, int64_t> m_prevResBytes;

	std::chrono::steady_clock::time_point m_lastAutoLog{};
	std::chrono::steady_clock::time_point m_lastLimitCheck{};
	std::chrono::steady_clock::time_point m_lastDumpTime{};
	std::atomic<bool> m_isAutoCapturing{ false };
};
}

DECLARE_INSTANCE_TYPE(fx::ServerMemoryDiagnostics);
