#include <StdInc.h>

#include <state/ServerMemoryDiagnostics.h>
#include <state/ServerGameState.h>

#include <ClientRegistry.h>
#include <GameServerComms.h>
#include <ResourceManager.h>
#include <ResourceScriptingComponent.h>
#include <ScriptEngine.h>
#include <ServerInstanceBaseRef.h>

#include <json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <sstream>

#ifdef _WIN32
#include <Windows.h>
#include <Psapi.h>
#pragma comment(lib, "Psapi.lib")
#else
#include <dirent.h>
#include <unistd.h>
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
#include <malloc.h>
#define FX_HAVE_MALLINFO2 1
#endif
#endif

namespace fx
{
namespace
{
std::string FormatMB(uint64_t bytes)
{
	return fmt::sprintf("%.2f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
}

std::string FormatGB(uint64_t bytes)
{
	return fmt::sprintf("%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
}

std::string FormatSignedMB(int64_t bytes)
{
	const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
	return fmt::sprintf("%+.2f MB", mb);
}

std::string SanitizeCsvField(std::string s)
{
	for (char& ch : s)
	{
		if (ch == ',' || ch == '\n' || ch == '\r' || ch == '"')
		{
			ch = '_';
		}
	}
	return s;
}

std::string FormatFileTimestamp()
{
	std::time_t t = std::time(nullptr);
	std::tm tmBuf{};
#ifdef _WIN32
	localtime_s(&tmBuf, &t);
#else
	localtime_r(&t, &tmBuf);
#endif
	char buf[32]{};
	std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tmBuf);
	return std::string(buf);
}

#ifndef _WIN32
uint64_t ParseProcKbValue(const std::string& line)
{
	const size_t colon = line.find(':');
	if (colon == std::string::npos)
	{
		return 0;
	}

	const char* ptr = line.c_str() + colon + 1;
	while (*ptr && std::isspace(static_cast<unsigned char>(*ptr)))
	{
		++ptr;
	}

	char* endPtr = nullptr;
	unsigned long long kb = std::strtoull(ptr, &endPtr, 10);
	return static_cast<uint64_t>(kb) * 1024ULL;
}

bool ReadUint64File(const char* path, uint64_t& outVal)
{
	std::ifstream f(path);
	if (!f.is_open())
	{
		return false;
	}

	std::string text;
	std::getline(f, text);
	if (text.empty() || text == "max")
	{
		return false;
	}

	char* endPtr = nullptr;
	unsigned long long val = std::strtoull(text.c_str(), &endPtr, 10);
	if (endPtr == text.c_str())
	{
		return false;
	}

	outVal = static_cast<uint64_t>(val);
	return true;
}
#endif
}

void ServerMemoryDiagnostics::AttachToObject(fx::ServerInstanceBase* instance)
{
	m_instance = instance;

	m_intervalVar = instance->AddVariable<int>("sv_memdiag_interval", ConVar_None, 0);
	m_fileVar = instance->AddVariable<std::string>("sv_memdiag_file", ConVar_None, "memdiag.csv");
	m_consoleVar = instance->AddVariable<bool>("sv_memdiag_console", ConVar_None, true);
	m_warnMbVar = instance->AddVariable<int>("sv_memdiag_warn_mb", ConVar_None, 100);

	m_dumpPctVar = instance->AddVariable<int>("sv_memdiag_dump_pct", ConVar_None, 85);
	m_dumpMbVar = instance->AddVariable<int>("sv_memdiag_dump_mb", ConVar_None, 0);
	m_dumpDirVar = instance->AddVariable<std::string>("sv_memdiag_dump_dir", ConVar_None, "memdiag_dumps");
	m_dumpCooldownVar = instance->AddVariable<int>("sv_memdiag_dump_cooldown", ConVar_None, 300);

	m_cmd0 = instance->AddCommand("memdiag", [this]()
	{
		HandleCommand("summary", "");
	});

	m_cmd1 = instance->AddCommand("memdiag", [this](std::string subcmd)
	{
		HandleCommand(subcmd, "");
	});

	m_cmd2 = instance->AddCommand("memdiag", [this](std::string subcmd, std::string arg)
	{
		HandleCommand(subcmd, arg);
	});

	auto resman = instance->GetComponent<fx::ResourceManager>();
	if (resman.GetRef())
	{
		resman->OnTick.Connect([this]()
		{
			OnMainTick();
		});
	}

	static std::once_flag s_nativeOnce;
	std::call_once(s_nativeOnce, []()
	{
		fx::ScriptEngine::RegisterNativeHandler("GET_MEMORY_DIAGNOSTICS", [](fx::ScriptContext& context)
		{
			static thread_local std::string s_jsonResult;
			s_jsonResult = "{}";

			auto resourceManager = fx::ResourceManager::GetCurrent();
			if (resourceManager)
			{
				auto instanceRef = resourceManager->GetComponent<fx::ServerInstanceBaseRef>();
				if (instanceRef.GetRef())
				{
					auto instance = instanceRef->Get();
					auto memDiag = instance ? instance->GetComponent<fx::ServerMemoryDiagnostics>() : nullptr;
					if (memDiag.GetRef())
					{
						// Native executes on main thread, so collect Lua stats directly without marshaling.
						MemorySnapshot snap = memDiag->CaptureSnapshot(false);
						s_jsonResult = memDiag->BuildSnapshotJson(snap, 30, nullptr, nullptr);
					}
				}
			}

			context.SetResult<const char*>(s_jsonResult.c_str());
		});
	});
}

void ServerMemoryDiagnostics::CollectMemoryLimitStats(ProcessMemoryStats& stats) const
{
#ifdef _WIN32
	MEMORYSTATUSEX memStatus{};
	memStatus.dwLength = sizeof(memStatus);
	if (GlobalMemoryStatusEx(&memStatus))
	{
		stats.hostTotalBytes = static_cast<uint64_t>(memStatus.ullTotalPhys);
		stats.hostAvailBytes = static_cast<uint64_t>(memStatus.ullAvailPhys);
		stats.memoryLimitBytes = stats.hostTotalBytes;
		stats.memoryLimitSource = "host_ram";
	}
#else
	std::ifstream meminfo("/proc/meminfo");
	std::string line;
	while (std::getline(meminfo, line))
	{
		if (line.rfind("MemTotal:", 0) == 0)
		{
			stats.hostTotalBytes = ParseProcKbValue(line);
		}
		else if (line.rfind("MemAvailable:", 0) == 0)
		{
			stats.hostAvailBytes = ParseProcKbValue(line);
		}
	}

	uint64_t cgroupLimit = 0;
	uint64_t cgroupCurrent = 0;

	if (ReadUint64File("/sys/fs/cgroup/memory.max", cgroupLimit))
	{
		ReadUint64File("/sys/fs/cgroup/memory.current", cgroupCurrent);
		stats.cgroupUsageBytes = cgroupCurrent;
		if (stats.hostTotalBytes > 0 && cgroupLimit > stats.hostTotalBytes)
		{
			stats.memoryLimitBytes = stats.hostTotalBytes;
			stats.memoryLimitSource = "host_ram";
		}
		else
		{
			stats.memoryLimitBytes = cgroupLimit;
			stats.memoryLimitSource = "cgroup_v2";
		}
		return;
	}

	if (ReadUint64File("/sys/fs/cgroup/memory/memory.limit_in_bytes", cgroupLimit))
	{
		// Cgroup v1 uses a very large sentinel (near INT64_MAX) when unlimited.
		const uint64_t maxReasonable = (stats.hostTotalBytes > 0) ? stats.hostTotalBytes : (1ULL << 50);
		if (cgroupLimit > 0 && cgroupLimit <= maxReasonable)
		{
			ReadUint64File("/sys/fs/cgroup/memory/memory.usage_in_bytes", cgroupCurrent);
			stats.cgroupUsageBytes = cgroupCurrent;
			stats.memoryLimitBytes = cgroupLimit;
			stats.memoryLimitSource = "cgroup_v1";
			return;
		}
	}

	if (stats.hostTotalBytes > 0)
	{
		stats.memoryLimitBytes = stats.hostTotalBytes;
		stats.memoryLimitSource = "host_ram";
	}
#endif
}

ProcessMemoryStats ServerMemoryDiagnostics::CollectProcessStats() const
{
	ProcessMemoryStats stats;

#ifdef _WIN32
	PROCESS_MEMORY_COUNTERS_EX pmc{};
	pmc.cb = sizeof(pmc);
	if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
	{
		stats.rssBytes = static_cast<uint64_t>(pmc.WorkingSetSize);
		stats.peakRssBytes = static_cast<uint64_t>(pmc.PeakWorkingSetSize);
		stats.privateBytes = static_cast<uint64_t>(pmc.PrivateUsage);
		stats.vmSizeBytes = static_cast<uint64_t>(pmc.PagefileUsage);
	}

	DWORD handleCount = 0;
	if (GetProcessHandleCount(GetCurrentProcess(), &handleCount))
	{
		stats.handleOrFdCount = static_cast<uint32_t>(handleCount);
	}
#else
	std::ifstream statusFile("/proc/self/status");
	std::string line;
	while (std::getline(statusFile, line))
	{
		if (line.rfind("VmSize:", 0) == 0)
		{
			stats.vmSizeBytes = ParseProcKbValue(line);
		}
		else if (line.rfind("VmRSS:", 0) == 0)
		{
			stats.rssBytes = ParseProcKbValue(line);
		}
		else if (line.rfind("VmHWM:", 0) == 0)
		{
			stats.peakRssBytes = ParseProcKbValue(line);
		}
		else if (line.rfind("RssAnon:", 0) == 0)
		{
			stats.anonRssBytes = ParseProcKbValue(line);
		}
		else if (line.rfind("RssFile:", 0) == 0)
		{
			stats.fileRssBytes = ParseProcKbValue(line);
		}
		else if (line.rfind("RssShmem:", 0) == 0)
		{
			stats.shmemRssBytes = ParseProcKbValue(line);
		}
		else if (line.rfind("Threads:", 0) == 0)
		{
			const size_t colon = line.find(':');
			if (colon != std::string::npos)
			{
				stats.threadCount = static_cast<uint32_t>(std::strtoul(line.c_str() + colon + 1, nullptr, 10));
			}
		}
	}
	stats.privateBytes = stats.anonRssBytes;

	if (DIR* dir = opendir("/proc/self/fd"))
	{
		uint32_t count = 0;
		while (struct dirent* ent = readdir(dir))
		{
			if (ent->d_name[0] != '.')
			{
				++count;
			}
		}
		closedir(dir);
		stats.handleOrFdCount = count;
	}

#ifdef FX_HAVE_MALLINFO2
	struct mallinfo2 mi = mallinfo2();
	stats.hasMallocStats = true;
	stats.mallocUsedBytes = static_cast<uint64_t>(mi.uordblks);
	stats.mallocFreeBytes = static_cast<uint64_t>(mi.fordblks);
	stats.mallocMmapBytes = static_cast<uint64_t>(mi.hblkhd);
	stats.mallocArenaBytes = static_cast<uint64_t>(mi.arena);
#endif
#endif

	CollectMemoryLimitStats(stats);
	return stats;
}

std::vector<ResourceMemoryEntry> ServerMemoryDiagnostics::CollectLuaResourceStats(int64_t& outTotalBytes, bool allowThreadMarshal, bool& outTimedOut) const
{
	outTotalBytes = 0;
	outTimedOut = false;

	std::vector<ResourceMemoryEntry> entries;
	if (!m_instance)
	{
		return entries;
	}

	auto resman = m_instance->GetComponent<fx::ResourceManager>();
	if (!resman.GetRef())
	{
		return entries;
	}

	auto gatherOnMainThread = [resman]() -> std::pair<int64_t, std::vector<ResourceMemoryEntry>>
	{
		int64_t total = 0;
		std::vector<ResourceMemoryEntry> list;

		resman->ForAllResources([&](const fwRefContainer<fx::Resource>& resource)
		{
			if (!resource.GetRef() || resource->GetState() != fx::ResourceState::Started)
			{
				return;
			}

			auto scripting = resource->GetComponent<fx::ResourceScriptingComponent>();
			if (!scripting.GetRef())
			{
				return;
			}

			int64_t resBytes = 0;
			bool hasMemRuntime = false;

			scripting->ForAllRuntimes([&](fx::OMPtr<IScriptRuntime> scRt)
			{
				fx::OMPtr<IScriptMemInfoRuntime> miRt;
				if (FX_SUCCEEDED(scRt.As<IScriptMemInfoRuntime>(&miRt)))
				{
					if (FX_SUCCEEDED(miRt->RequestMemoryUsage()))
					{
						int64_t rtBytes = 0;
						if (FX_SUCCEEDED(miRt->GetMemoryUsage(&rtBytes)))
						{
							resBytes += rtBytes;
							hasMemRuntime = true;
						}
					}
				}
			});

			if (hasMemRuntime)
			{
				ResourceMemoryEntry e;
				e.name = resource->GetName();
				e.bytes = resBytes;
				total += resBytes;
				list.push_back(std::move(e));
			}
		});

		std::sort(list.begin(), list.end(), [](const ResourceMemoryEntry& a, const ResourceMemoryEntry& b)
		{
			return a.bytes > b.bytes;
		});

		return { total, std::move(list) };
	};

	if (!allowThreadMarshal)
	{
		auto res = gatherOnMainThread();
		outTotalBytes = res.first;
		return std::move(res.second);
	}

	using ResultPair = std::pair<int64_t, std::vector<ResourceMemoryEntry>>;
	auto promisePtr = std::make_shared<std::promise<ResultPair>>();
	auto future = promisePtr->get_future();

	gscomms_execute_callback_on_main_thread([gatherOnMainThread, promisePtr]()
	{
		try
		{
			promisePtr->set_value(gatherOnMainThread());
		}
		catch (...)
		{
			promisePtr->set_value({ 0, {} });
		}
	});

	if (future.wait_for(std::chrono::milliseconds(2000)) == std::future_status::ready)
	{
		auto res = future.get();
		outTotalBytes = res.first;
		return std::move(res.second);
	}

	outTimedOut = true;
	return entries;
}

std::vector<MemoryMappingInfo> ServerMemoryDiagnostics::CollectMemoryMappings(uint64_t minRssBytes, std::string* outRollupText) const
{
	std::vector<MemoryMappingInfo> regions;

#ifndef _WIN32
	if (outRollupText)
	{
		outRollupText->clear();
		std::ifstream rollup("/proc/self/smaps_rollup");
		if (rollup.is_open())
		{
			std::string line;
			while (std::getline(rollup, line))
			{
				if (line.rfind("Rss:", 0) == 0 || line.rfind("Pss:", 0) == 0 ||
					line.rfind("Anonymous:", 0) == 0 || line.rfind("Private_Dirty:", 0) == 0 ||
					line.rfind("Private_Clean:", 0) == 0 || line.rfind("Swap:", 0) == 0)
				{
					*outRollupText += "  " + line + "\n";
				}
			}
		}
	}

	std::ifstream smaps("/proc/self/smaps");
	if (!smaps.is_open())
	{
		return regions;
	}

	MemoryMappingInfo current;
	bool hasCurrent = false;
	std::string line;

	while (std::getline(smaps, line))
	{
		if (!line.empty() && std::isxdigit(static_cast<unsigned char>(line[0])) && line.find('-') != std::string::npos)
		{
			if (hasCurrent && current.rssBytes >= minRssBytes)
			{
				regions.push_back(std::move(current));
			}
			current = MemoryMappingInfo{};
			current.header = line;
			hasCurrent = true;
		}
		else if (hasCurrent)
		{
			if (line.rfind("Rss:", 0) == 0)
			{
				current.rssBytes = ParseProcKbValue(line);
			}
			else if (line.rfind("Anonymous:", 0) == 0)
			{
				current.anonBytes = ParseProcKbValue(line);
			}
			else if (line.rfind("Private_Dirty:", 0) == 0)
			{
				current.dirtyBytes = ParseProcKbValue(line);
			}
			else if (line.rfind("Swap:", 0) == 0)
			{
				current.swapBytes = ParseProcKbValue(line);
			}
		}
	}

	if (hasCurrent && current.rssBytes >= minRssBytes)
	{
		regions.push_back(std::move(current));
	}

	std::sort(regions.begin(), regions.end(), [](const MemoryMappingInfo& a, const MemoryMappingInfo& b)
	{
		return a.rssBytes > b.rssBytes;
	});
#endif

	return regions;
}

std::string ServerMemoryDiagnostics::BuildSnapshotJson(
	const MemorySnapshot& snap,
	size_t maxResources,
	const std::vector<MemoryMappingInfo>* mappings,
	const std::string* reason) const
{
	nlohmann::json j;
	j["timestampMs"] = snap.timestampMs;
	if (reason)
	{
		j["dumpReason"] = *reason;
	}

	j["process"]["rssBytes"] = snap.process.rssBytes;
	j["process"]["vmSizeBytes"] = snap.process.vmSizeBytes;
	j["process"]["anonRssBytes"] = snap.process.anonRssBytes;
	j["process"]["fileRssBytes"] = snap.process.fileRssBytes;
	j["process"]["shmemRssBytes"] = snap.process.shmemRssBytes;
	j["process"]["privateBytes"] = snap.process.privateBytes;
	j["process"]["peakRssBytes"] = snap.process.peakRssBytes;
	j["process"]["memoryLimitBytes"] = snap.process.memoryLimitBytes;
	j["process"]["memoryLimitSource"] = snap.process.memoryLimitSource;
	j["process"]["cgroupUsageBytes"] = snap.process.cgroupUsageBytes;
	j["process"]["hostTotalBytes"] = snap.process.hostTotalBytes;
	j["process"]["hostAvailBytes"] = snap.process.hostAvailBytes;
	j["process"]["threadCount"] = snap.process.threadCount;
	j["process"]["handleOrFdCount"] = snap.process.handleOrFdCount;

	if (snap.process.hasMallocStats)
	{
		j["process"]["mallocUsedBytes"] = snap.process.mallocUsedBytes;
		j["process"]["mallocFreeBytes"] = snap.process.mallocFreeBytes;
		j["process"]["mallocMmapBytes"] = snap.process.mallocMmapBytes;
		j["process"]["mallocArenaBytes"] = snap.process.mallocArenaBytes;
	}

	j["luaTimedOut"] = snap.luaTimedOut;
	j["luaTotalBytes"] = snap.totalLuaBytes;
	j["unaccountedBytes"] = snap.unaccountedBytes;

	j["oneSync"]["totalEntities"] = snap.oneSync.totalEntities;
	j["oneSync"]["deletingEntities"] = snap.oneSync.deletingEntities;
	j["oneSync"]["keepEntities"] = snap.oneSync.keepEntities;
	j["oneSync"]["preventDeleteEntities"] = snap.oneSync.preventDeleteEntities;
	j["oneSync"]["scriptOwnedEntities"] = snap.oneSync.scriptOwnedEntities;
	j["oneSync"]["entitiesWithStateBag"] = snap.oneSync.entitiesWithStateBag;
	j["oneSync"]["entitiesByType"] = snap.oneSync.entitiesByType;
	j["oneSync"]["clientCount"] = snap.oneSync.clientCount;
	j["oneSync"]["totalSyncedEntities"] = snap.oneSync.totalSyncedEntities;
	j["oneSync"]["totalEntitiesToDestroy"] = snap.oneSync.totalEntitiesToDestroy;
	j["oneSync"]["totalPendingCreates"] = snap.oneSync.totalPendingCreates;
	j["oneSync"]["totalFrameStates"] = snap.oneSync.totalFrameStates;
	j["oneSync"]["totalClientObjectIds"] = snap.oneSync.totalClientObjectIds;
	j["oneSync"]["hiddenPlayers"] = snap.oneSync.hiddenPlayers;
	j["oneSync"]["invinciblePlayers"] = snap.oneSync.invinciblePlayers;
	j["oneSync"]["playerMaxVelocityEntries"] = snap.oneSync.playerMaxVelocityEntries;
	j["oneSync"]["speedExceededEntries"] = snap.oneSync.speedExceededEntries;
	j["oneSync"]["sceneCount"] = snap.oneSync.sceneCount;
	j["oneSync"]["sceneEntityMappings"] = snap.oneSync.sceneEntityMappings;
	j["oneSync"]["sceneParticipants"] = snap.oneSync.sceneParticipants;
	j["oneSync"]["sceneSyncedClients"] = snap.oneSync.sceneSyncedClients;

	nlohmann::json resArr = nlohmann::json::array();
	const size_t limit = (maxResources == 0) ? snap.resources.size() : (std::min)(snap.resources.size(), maxResources);
	for (size_t i = 0; i < limit; ++i)
	{
		const auto& r = snap.resources[i];
		resArr.push_back({
			{ "name", r.name },
			{ "bytes", r.bytes },
			{ "deltaPrevBytes", r.deltaPrevBytes },
			{ "deltaBaseBytes", r.deltaBaseBytes }
		});
	}
	j["luaResources"] = std::move(resArr);

	if (mappings)
	{
		nlohmann::json mapArr = nlohmann::json::array();
		const size_t mapLimit = (std::min<size_t>)(mappings->size(), 100);
		for (size_t i = 0; i < mapLimit; ++i)
		{
			const auto& m = (*mappings)[i];
			mapArr.push_back({
				{ "header", m.header },
				{ "rssBytes", m.rssBytes },
				{ "anonBytes", m.anonBytes },
				{ "dirtyBytes", m.dirtyBytes },
				{ "swapBytes", m.swapBytes }
			});
		}
		j["memoryMappings"] = std::move(mapArr);
	}

	return j.dump(reason ? 2 : -1, ' ', false, nlohmann::json::error_handler_t::replace);
}

void ServerMemoryDiagnostics::ApplyDeltas(MemorySnapshot& snapshot, bool updatePrev)
{
	std::lock_guard<std::mutex> lock(m_historyMutex);

	if (!m_hasBaseline)
	{
		m_hasBaseline = true;
		m_prevRssBytes = snapshot.process.rssBytes;

		for (const auto& r : snapshot.resources)
		{
			m_baselineResBytes[r.name] = r.bytes;
			m_prevResBytes[r.name] = r.bytes;
		}
	}

	for (auto& r : snapshot.resources)
	{
		auto prevIt = m_prevResBytes.find(r.name);
		r.deltaPrevBytes = (prevIt != m_prevResBytes.end()) ? (r.bytes - prevIt->second) : r.bytes;

		auto baseIt = m_baselineResBytes.find(r.name);
		if (baseIt == m_baselineResBytes.end())
		{
			m_baselineResBytes[r.name] = r.bytes;
			r.deltaBaseBytes = 0;
		}
		else
		{
			r.deltaBaseBytes = r.bytes - baseIt->second;
		}

		if (updatePrev)
		{
			m_prevResBytes[r.name] = r.bytes;
		}
	}

	if (updatePrev)
	{
		m_prevRssBytes = snapshot.process.rssBytes;
	}
}

MemorySnapshot ServerMemoryDiagnostics::CaptureSnapshot(bool allowThreadMarshal)
{
	MemorySnapshot snap;
	snap.timestampMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::system_clock::now().time_since_epoch()).count();
	snap.process = CollectProcessStats();

	if (m_instance)
	{
		auto sgs = m_instance->GetComponent<fx::ServerGameState>();
		if (sgs.GetRef())
		{
			sgs->CollectMemoryDiagnostics(snap.oneSync);
		}
	}

	snap.resources = CollectLuaResourceStats(snap.totalLuaBytes, allowThreadMarshal, snap.luaTimedOut);

	const uint64_t referenceBytes = (snap.process.anonRssBytes > 0)
		? snap.process.anonRssBytes
		: ((snap.process.privateBytes > 0) ? snap.process.privateBytes : snap.process.rssBytes);
	snap.unaccountedBytes = static_cast<int64_t>(referenceBytes) - snap.totalLuaBytes;

	ApplyDeltas(snap, true);
	return snap;
}

void ServerMemoryDiagnostics::ResetBaseline()
{
	std::lock_guard<std::mutex> lock(m_historyMutex);
	m_hasBaseline = false;
	m_prevRssBytes = 0;
	m_baselineResBytes.clear();
	m_prevResBytes.clear();
}

std::string ServerMemoryDiagnostics::SaveDiagnosticDump(const std::string& reason, const MemorySnapshot* existingSnap, bool allowThreadMarshal)
{
	MemorySnapshot snap = existingSnap ? *existingSnap : CaptureSnapshot(allowThreadMarshal);

	std::string rollupText;
	std::vector<MemoryMappingInfo> mappings = CollectMemoryMappings(256ULL * 1024ULL, &rollupText);

	std::lock_guard<std::mutex> dumpLock(m_dumpMutex);

	const std::string dir = (m_dumpDirVar && !m_dumpDirVar->GetValue().empty())
		? m_dumpDirVar->GetValue()
		: std::string("memdiag_dumps");

	std::error_code ec;
	std::filesystem::create_directories(dir, ec);

	const std::string stamp = FormatFileTimestamp();
	const std::string basePath = (std::filesystem::path(dir) / ("memdiag_dump_" + stamp)).string();
	const std::string txtPath = basePath + ".txt";
	const std::string jsonPath = basePath + ".json";

	{
		std::ofstream txt(txtPath, std::ios::out | std::ios::trunc);
		if (txt.is_open())
		{
			txt << "=== FXServer Memory Diagnostic Dump ===\n";
			txt << "Reason: " << reason << "\n";
			txt << "TimestampMs: " << snap.timestampMs << "\n\n";

			txt << "[Process]\n";
			txt << "  RSS=" << FormatMB(snap.process.rssBytes) << " (" << FormatGB(snap.process.rssBytes) << ")\n";
			txt << "  PeakRSS=" << FormatMB(snap.process.peakRssBytes) << "\n";
			txt << "  VmSize=" << FormatMB(snap.process.vmSizeBytes) << "\n";
			txt << "  AnonRSS/Private=" << FormatMB(snap.process.anonRssBytes > 0 ? snap.process.anonRssBytes : snap.process.privateBytes) << "\n";
			txt << "  FileRSS=" << FormatMB(snap.process.fileRssBytes) << " | Shmem=" << FormatMB(snap.process.shmemRssBytes) << "\n";
			if (snap.process.memoryLimitBytes > 0)
			{
				const uint64_t usedForPct = (snap.process.cgroupUsageBytes > 0) ? snap.process.cgroupUsageBytes : snap.process.rssBytes;
				const double pct = (static_cast<double>(usedForPct) / static_cast<double>(snap.process.memoryLimitBytes)) * 100.0;
				txt << "  Limit=" << FormatGB(snap.process.memoryLimitBytes)
					<< " (" << snap.process.memoryLimitSource << ") | Used=" << fmt::sprintf("%.1f%%", pct) << "\n";
			}
			txt << "  Threads=" << snap.process.threadCount << " | Handles/FDs=" << snap.process.handleOrFdCount << "\n";
			if (snap.process.hasMallocStats)
			{
				txt << "  Malloc(mallinfo2): Used=" << FormatMB(snap.process.mallocUsedBytes)
					<< " | FreeInArena=" << FormatMB(snap.process.mallocFreeBytes)
					<< " | MmapBlocks=" << FormatMB(snap.process.mallocMmapBytes)
					<< " | Arena=" << FormatMB(snap.process.mallocArenaBytes) << "\n";
			}
			txt << "\n";

			txt << "[Breakdown]\n";
			if (snap.luaTimedOut)
			{
				txt << "  LuaTotal: TIMED OUT (>2000ms waiting for main thread)\n";
			}
			else
			{
				txt << "  LuaTotal=" << FormatMB(static_cast<uint64_t>(std::max<int64_t>(0, snap.totalLuaBytes)))
					<< " (" << snap.resources.size() << " resources)\n";
				txt << "  Unaccounted(C++/V8/Node/Heap)=" << FormatSignedMB(snap.unaccountedBytes) << "\n";
			}
			txt << "\n";

			txt << "[OneSync]\n";
			txt << "  Entities=" << snap.oneSync.totalEntities
				<< " (scriptOwned=" << snap.oneSync.scriptOwnedEntities
				<< ", keep=" << snap.oneSync.keepEntities
				<< ", preventDelete=" << snap.oneSync.preventDeleteEntities
				<< ", deleting=" << snap.oneSync.deletingEntities
				<< ", withStateBag=" << snap.oneSync.entitiesWithStateBag << ")\n";
			txt << "  ByType:";
			for (const auto& [typeName, cnt] : snap.oneSync.entitiesByType)
			{
				txt << " " << typeName << "=" << cnt;
			}
			txt << "\n";
			txt << "  Clients=" << snap.oneSync.clientCount
				<< " (syncedEntities=" << snap.oneSync.totalSyncedEntities
				<< ", entitiesToDestroy=" << snap.oneSync.totalEntitiesToDestroy
				<< ", pendingCreates=" << snap.oneSync.totalPendingCreates
				<< ", frameStates=" << snap.oneSync.totalFrameStates
				<< ", objectIds=" << snap.oneSync.totalClientObjectIds << ")\n";
			txt << "  Scenes=" << snap.oneSync.sceneCount
				<< " (entityMap=" << snap.oneSync.sceneEntityMappings
				<< ", participants=" << snap.oneSync.sceneParticipants
				<< ", syncedClients=" << snap.oneSync.sceneSyncedClients << ")\n\n";

			if (!snap.resources.empty())
			{
				txt << "[All Lua Resources by Memory (" << snap.resources.size() << ")]\n";
				for (size_t i = 0; i < snap.resources.size(); ++i)
				{
					const auto& r = snap.resources[i];
					txt << fmt::sprintf("  %3llu. %-32s %10s  (dPrev: %s, dBase: %s)\n",
						static_cast<unsigned long long>(i + 1),
						r.name,
						FormatMB(static_cast<uint64_t>(std::max<int64_t>(0, r.bytes))),
						FormatSignedMB(r.deltaPrevBytes),
						FormatSignedMB(r.deltaBaseBytes));
				}
				txt << "\n";

				std::vector<ResourceMemoryEntry> byGrowth = snap.resources;
				std::sort(byGrowth.begin(), byGrowth.end(), [](const ResourceMemoryEntry& a, const ResourceMemoryEntry& b)
				{
					return a.deltaBaseBytes > b.deltaBaseBytes;
				});
				const size_t growthLimit = (std::min<size_t>)(byGrowth.size(), 30);
				txt << "[Top " << growthLimit << " Lua Resources by Growth]\n";
				for (size_t i = 0; i < growthLimit; ++i)
				{
					const auto& r = byGrowth[i];
					txt << fmt::sprintf("  %3llu. %-32s %10s  (dBase: %s)\n",
						static_cast<unsigned long long>(i + 1),
						r.name,
						FormatMB(static_cast<uint64_t>(std::max<int64_t>(0, r.bytes))),
						FormatSignedMB(r.deltaBaseBytes));
				}
				txt << "\n";
			}

			if (!rollupText.empty())
			{
				txt << "[/proc/self/smaps_rollup]\n" << rollupText << "\n";
			}

			if (!mappings.empty())
			{
				const size_t mapLimit = (std::min<size_t>)(mappings.size(), 100);
				txt << "[Top " << mapLimit << " Memory Mappings (>= 256 KB RSS)]\n";
				for (size_t i = 0; i < mapLimit; ++i)
				{
					const auto& m = mappings[i];
					txt << fmt::sprintf("  %3llu. RSS=%9s | Anon=%9s | Dirty=%9s | Swap=%9s | %s\n",
						static_cast<unsigned long long>(i + 1),
						FormatMB(m.rssBytes),
						FormatMB(m.anonBytes),
						FormatMB(m.dirtyBytes),
						FormatMB(m.swapBytes),
						m.header);
				}
			}

			txt.flush();
		}
	}

	{
		std::ofstream js(jsonPath, std::ios::out | std::ios::trunc);
		if (js.is_open())
		{
			js << BuildSnapshotJson(snap, 0, &mappings, &reason);
			js.flush();
		}
	}

	console::Printf("memdiag", "[DUMP SAVED] reason='%s' | txt=%s | json=%s\n", reason, txtPath, jsonPath);
	return txtPath;
}

void ServerMemoryDiagnostics::HandleCommand(const std::string& subcmd, const std::string& arg)
{
	std::string cmd = subcmd;
	std::transform(cmd.begin(), cmd.end(), cmd.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

	if (cmd == "help" || cmd == "?")
	{
		console::Printf("memdiag",
			"Usage:\n"
			"  memdiag [summary]      - Full memory summary (OS, limit, Lua total, Unaccounted C++/V8, OneSync, top resources)\n"
			"  memdiag top [N]        - Top N Lua resources by memory (default 20)\n"
			"  memdiag growth [N]     - Top N Lua resources sorted by growth since baseline (default 20)\n"
			"  memdiag state          - Detailed ServerGameState / OneSync / SynchronizedSceneManager counts\n"
			"  memdiag maps [N]       - (Linux) Top N largest /proc/self/smaps memory regions\n"
			"  memdiag dump           - Save full diagnostic dump (.txt + .json) to sv_memdiag_dump_dir\n"
			"  memdiag reset          - Reset delta baseline\n"
			"ConVars: sv_memdiag_interval (sec, 0=off), sv_memdiag_file (memdiag.csv), sv_memdiag_console (1), sv_memdiag_warn_mb (100)\n"
			"Dump ConVars: sv_memdiag_dump_pct (85%%), sv_memdiag_dump_mb (0=off), sv_memdiag_dump_dir (memdiag_dumps), sv_memdiag_dump_cooldown (300s)\n");
		return;
	}

	if (cmd == "reset")
	{
		ResetBaseline();
		CaptureSnapshot(true);
		console::Printf("memdiag", "Baseline reset to current memory snapshot.\n");
		return;
	}

	if (cmd == "dump")
	{
		SaveDiagnosticDump("manual", nullptr, true);
		return;
	}

	size_t count = 20;
	if (!arg.empty())
	{
		long parsed = std::strtol(arg.c_str(), nullptr, 10);
		if (parsed > 0)
		{
			count = static_cast<size_t>(std::min<long>(parsed, 200));
		}
	}

	if (cmd == "maps")
	{
		PrintMemoryMaps(count);
		return;
	}

	MemorySnapshot snap = CaptureSnapshot(true);

	if (cmd == "top")
	{
		PrintTopResources(snap, count, false);
	}
	else if (cmd == "growth")
	{
		PrintTopResources(snap, count, true);
	}
	else if (cmd == "state")
	{
		PrintOneSyncState(snap);
	}
	else
	{
		PrintSummary(snap, 10);
	}
}

void ServerMemoryDiagnostics::PrintSummary(const MemorySnapshot& snap, size_t topCount) const
{
	console::Printf("memdiag", "=== Server Memory Diagnostics ===\n");
	console::Printf("memdiag", "Process: RSS=%s | PeakRSS=%s | VmSize=%s | Private/Anon=%s | FileRSS=%s | Shmem=%s\n",
		FormatMB(snap.process.rssBytes),
		FormatMB(snap.process.peakRssBytes),
		FormatMB(snap.process.vmSizeBytes),
		FormatMB(snap.process.anonRssBytes > 0 ? snap.process.anonRssBytes : snap.process.privateBytes),
		FormatMB(snap.process.fileRssBytes),
		FormatMB(snap.process.shmemRssBytes));

	if (snap.process.memoryLimitBytes > 0)
	{
		const uint64_t usedForPct = (snap.process.cgroupUsageBytes > 0) ? snap.process.cgroupUsageBytes : snap.process.rssBytes;
		const double pct = (static_cast<double>(usedForPct) / static_cast<double>(snap.process.memoryLimitBytes)) * 100.0;
		console::Printf("memdiag", "Limit: %s (%s) | Used=%s (%.1f%%) | HostAvail=%s\n",
			FormatGB(snap.process.memoryLimitBytes),
			snap.process.memoryLimitSource,
			FormatGB(usedForPct),
			pct,
			FormatGB(snap.process.hostAvailBytes));
	}

	console::Printf("memdiag", "Runtime: Threads=%u | Handles/FDs=%u\n",
		snap.process.threadCount,
		snap.process.handleOrFdCount);

	if (snap.process.hasMallocStats)
	{
		console::Printf("memdiag", "Allocator (mallinfo2): Used=%s | FreeInArena=%s | MmapBlocks=%s | Arena=%s\n",
			FormatMB(snap.process.mallocUsedBytes),
			FormatMB(snap.process.mallocFreeBytes),
			FormatMB(snap.process.mallocMmapBytes),
			FormatMB(snap.process.mallocArenaBytes));
	}

	if (snap.luaTimedOut)
	{
		console::Printf("memdiag", "Lua VMs: [TIMED OUT waiting for main thread >2000ms - main thread may be stalled!]\n");
	}
	else
	{
		console::Printf("memdiag", "Breakdown: LuaTotal=%s (%llu resources) | Unaccounted (C++/V8/Node/Heap)=%s\n",
			FormatMB(static_cast<uint64_t>(std::max<int64_t>(0, snap.totalLuaBytes))),
			static_cast<unsigned long long>(snap.resources.size()),
			FormatSignedMB(snap.unaccountedBytes));
	}

	console::Printf("memdiag", "OneSync: Entities=%llu (Keep=%llu, PreventDel=%llu, Deleting=%llu, StateBags=%llu) | Clients=%llu (SyncedEnts=%llu, ToDestroy=%llu) | Scenes=%llu\n",
		static_cast<unsigned long long>(snap.oneSync.totalEntities),
		static_cast<unsigned long long>(snap.oneSync.keepEntities),
		static_cast<unsigned long long>(snap.oneSync.preventDeleteEntities),
		static_cast<unsigned long long>(snap.oneSync.deletingEntities),
		static_cast<unsigned long long>(snap.oneSync.entitiesWithStateBag),
		static_cast<unsigned long long>(snap.oneSync.clientCount),
		static_cast<unsigned long long>(snap.oneSync.totalSyncedEntities),
		static_cast<unsigned long long>(snap.oneSync.totalEntitiesToDestroy),
		static_cast<unsigned long long>(snap.oneSync.sceneCount));

	if (!snap.resources.empty())
	{
		PrintTopResources(snap, topCount, false);
		PrintTopResources(snap, (std::min<size_t>)(topCount, 5), true);
	}
}

void ServerMemoryDiagnostics::PrintTopResources(const MemorySnapshot& snap, size_t topCount, bool sortByGrowth) const
{
	if (snap.luaTimedOut)
	{
		console::Printf("memdiag", "Lua stats unavailable (main thread timed out).\n");
		return;
	}

	std::vector<ResourceMemoryEntry> sorted = snap.resources;
	if (sortByGrowth)
	{
		std::sort(sorted.begin(), sorted.end(), [](const ResourceMemoryEntry& a, const ResourceMemoryEntry& b)
		{
			return a.deltaBaseBytes > b.deltaBaseBytes;
		});
		console::Printf("memdiag", "--- Top %llu Lua Resources by Growth (since baseline) ---\n",
			static_cast<unsigned long long>((std::min)(topCount, sorted.size())));
	}
	else
	{
		console::Printf("memdiag", "--- Top %llu Lua Resources by Memory ---\n",
			static_cast<unsigned long long>((std::min)(topCount, sorted.size())));
	}

	const size_t limit = (std::min)(topCount, sorted.size());
	for (size_t i = 0; i < limit; ++i)
	{
		const auto& r = sorted[i];
		console::Printf("memdiag", "  %2llu. %-32s %10s  (dPrev: %s, dBase: %s)\n",
			static_cast<unsigned long long>(i + 1),
			r.name,
			FormatMB(static_cast<uint64_t>(std::max<int64_t>(0, r.bytes))),
			FormatSignedMB(r.deltaPrevBytes),
			FormatSignedMB(r.deltaBaseBytes));
	}
}

void ServerMemoryDiagnostics::PrintOneSyncState(const MemorySnapshot& snap) const
{
	const auto& os = snap.oneSync;
	console::Printf("memdiag", "=== OneSync & ServerGameState Breakdown ===\n");
	console::Printf("memdiag", "Entities: total=%llu, scriptOwned=%llu, keep=%llu, preventDelete=%llu, deleting=%llu, withStateBag=%llu\n",
		static_cast<unsigned long long>(os.totalEntities),
		static_cast<unsigned long long>(os.scriptOwnedEntities),
		static_cast<unsigned long long>(os.keepEntities),
		static_cast<unsigned long long>(os.preventDeleteEntities),
		static_cast<unsigned long long>(os.deletingEntities),
		static_cast<unsigned long long>(os.entitiesWithStateBag));

	std::string typeLine;
	for (const auto& [typeName, cnt] : os.entitiesByType)
	{
		if (!typeLine.empty())
		{
			typeLine += ", ";
		}
		typeLine += fmt::sprintf("%s=%llu", typeName, static_cast<unsigned long long>(cnt));
	}
	console::Printf("memdiag", "ByType: %s\n", typeLine.empty() ? "none" : typeLine);

	console::Printf("memdiag", "Clients (%llu): syncedEntities=%llu, entitiesToDestroy=%llu, pendingCreates=%llu, frameStates=%llu, objectIds=%llu\n",
		static_cast<unsigned long long>(os.clientCount),
		static_cast<unsigned long long>(os.totalSyncedEntities),
		static_cast<unsigned long long>(os.totalEntitiesToDestroy),
		static_cast<unsigned long long>(os.totalPendingCreates),
		static_cast<unsigned long long>(os.totalFrameStates),
		static_cast<unsigned long long>(os.totalClientObjectIds));

	console::Printf("memdiag", "PlayerSets: hidden=%llu, invincible=%llu, maxVel=%llu, speedExceeded=%llu\n",
		static_cast<unsigned long long>(os.hiddenPlayers),
		static_cast<unsigned long long>(os.invinciblePlayers),
		static_cast<unsigned long long>(os.playerMaxVelocityEntries),
		static_cast<unsigned long long>(os.speedExceededEntries));

	console::Printf("memdiag", "SyncedScenes: scenes=%llu, entityMap=%llu, participants=%llu, syncedClients=%llu\n",
		static_cast<unsigned long long>(os.sceneCount),
		static_cast<unsigned long long>(os.sceneEntityMappings),
		static_cast<unsigned long long>(os.sceneParticipants),
		static_cast<unsigned long long>(os.sceneSyncedClients));
}

void ServerMemoryDiagnostics::PrintMemoryMaps(size_t topCount) const
{
#ifdef _WIN32
	console::Printf("memdiag", "'memdiag maps' is only supported on Linux (/proc/self/smaps).\n");
#else
	std::string rollupText;
	std::vector<MemoryMappingInfo> regions = CollectMemoryMappings(1024ULL * 1024ULL, &rollupText);

	if (!rollupText.empty())
	{
		console::Printf("memdiag", "=== /proc/self/smaps_rollup ===\n%s", rollupText);
	}

	if (regions.empty())
	{
		console::Printf("memdiag", "No regions >= 1 MB RSS found (or failed to open /proc/self/smaps).\n");
		return;
	}

	const size_t limit = (std::min)(topCount, regions.size());
	console::Printf("memdiag", "--- Top %llu Memory Mappings (>= 1 MB RSS) ---\n", static_cast<unsigned long long>(limit));
	for (size_t i = 0; i < limit; ++i)
	{
		const auto& r = regions[i];
		console::Printf("memdiag", "  %2llu. RSS=%9s | Anon=%9s | %s\n",
			static_cast<unsigned long long>(i + 1), FormatMB(r.rssBytes), FormatMB(r.anonBytes), r.header);
	}
#endif
}

void ServerMemoryDiagnostics::WriteCsvRow(const MemorySnapshot& snap)
{
	if (!m_fileVar)
	{
		return;
	}

	const std::string path = m_fileVar->GetValue();
	if (path.empty())
	{
		return;
	}

	std::ofstream out(path, std::ios::app);
	if (!out.is_open())
	{
		return;
	}

	if (out.tellp() == 0)
	{
		out << "timestamp_ms,rss_mb,anon_rss_mb,file_rss_mb,lua_total_mb,unaccounted_mb,entities,clients,scenes,top_lua_res,top_lua_mb,top_growth_res,top_growth_mb\n";
	}

	std::string topRes = "none";
	double topMb = 0.0;
	if (!snap.resources.empty())
	{
		topRes = SanitizeCsvField(snap.resources[0].name);
		topMb = static_cast<double>(snap.resources[0].bytes) / (1024.0 * 1024.0);
	}

	std::string topGrowthRes = "none";
	double topGrowthMb = 0.0;
	for (const auto& r : snap.resources)
	{
		const double g = static_cast<double>(r.deltaBaseBytes) / (1024.0 * 1024.0);
		if (topGrowthRes == "none" || g > topGrowthMb)
		{
			topGrowthRes = SanitizeCsvField(r.name);
			topGrowthMb = g;
		}
	}

	const double rssMb = static_cast<double>(snap.process.rssBytes) / (1024.0 * 1024.0);
	const uint64_t anonOrPriv = (snap.process.anonRssBytes > 0) ? snap.process.anonRssBytes : snap.process.privateBytes;
	const double anonMb = static_cast<double>(anonOrPriv) / (1024.0 * 1024.0);
	const double fileMb = static_cast<double>(snap.process.fileRssBytes) / (1024.0 * 1024.0);
	const double luaMb = static_cast<double>(snap.totalLuaBytes) / (1024.0 * 1024.0);
	const double unaccMb = static_cast<double>(snap.unaccountedBytes) / (1024.0 * 1024.0);

	out << fmt::sprintf("%lld,%.2f,%.2f,%.2f,%.2f,%.2f,%llu,%llu,%llu,%s,%.2f,%s,%.2f\n",
		static_cast<long long>(snap.timestampMs),
		rssMb,
		anonMb,
		fileMb,
		luaMb,
		unaccMb,
		static_cast<unsigned long long>(snap.oneSync.totalEntities),
		static_cast<unsigned long long>(snap.oneSync.clientCount),
		static_cast<unsigned long long>(snap.oneSync.sceneCount),
		topRes,
		topMb,
		topGrowthRes,
		topGrowthMb);
}

void ServerMemoryDiagnostics::CheckAutoDump(const MemorySnapshot* optionalSnap, bool onMainThread)
{
	const int dumpPct = m_dumpPctVar ? m_dumpPctVar->GetValue() : 0;
	const int dumpMb = m_dumpMbVar ? m_dumpMbVar->GetValue() : 0;
	if (dumpPct <= 0 && dumpMb <= 0)
	{
		return;
	}

	const auto now = std::chrono::steady_clock::now();
	const int cooldownSec = m_dumpCooldownVar ? (std::max)(10, m_dumpCooldownVar->GetValue()) : 300;
	if (m_lastDumpTime.time_since_epoch().count() != 0 &&
		(now - m_lastDumpTime) < std::chrono::seconds(cooldownSec))
	{
		return;
	}

	ProcessMemoryStats proc = optionalSnap ? optionalSnap->process : CollectProcessStats();
	std::string triggerReason;

	if (dumpMb > 0)
	{
		const uint64_t thresholdBytes = static_cast<uint64_t>(dumpMb) * 1024ULL * 1024ULL;
		if (proc.rssBytes >= thresholdBytes)
		{
			triggerReason = fmt::sprintf("rss_limit_mb (%s >= %d MB)", FormatMB(proc.rssBytes), dumpMb);
		}
	}

	if (triggerReason.empty() && dumpPct > 0 && proc.memoryLimitBytes > 0)
	{
		const uint64_t usedBytes = (proc.cgroupUsageBytes > 0) ? proc.cgroupUsageBytes : proc.rssBytes;
		const double pct = (static_cast<double>(usedBytes) / static_cast<double>(proc.memoryLimitBytes)) * 100.0;
		if (pct >= static_cast<double>(dumpPct))
		{
			triggerReason = fmt::sprintf("ram_pct_limit (%.1f%% >= %d%% of %s %s)",
				pct, dumpPct, FormatGB(proc.memoryLimitBytes), proc.memoryLimitSource);
		}
	}

	if (!triggerReason.empty())
	{
		m_lastDumpTime = now;
		console::Printf("memdiag", "[CRITICAL] Memory threshold reached: %s — saving diagnostic dump!\n", triggerReason);
		SaveDiagnosticDump(triggerReason, optionalSnap, !onMainThread);
	}
}

void ServerMemoryDiagnostics::OnMainTick()
{
	const auto now = std::chrono::steady_clock::now();
	const int intervalSec = m_intervalVar ? m_intervalVar->GetValue() : 0;
	const bool doPeriodic = (intervalSec > 0) &&
		(m_lastAutoLog.time_since_epoch().count() == 0 || (now - m_lastAutoLog) >= std::chrono::seconds(intervalSec));
	const bool doLimitCheck = !doPeriodic &&
		(m_lastLimitCheck.time_since_epoch().count() == 0 || (now - m_lastLimitCheck) >= std::chrono::seconds(5));

	if (!doPeriodic && !doLimitCheck)
	{
		return;
	}

	if (m_isAutoCapturing.exchange(true))
	{
		return;
	}

	struct AutoCaptureGuard
	{
		std::atomic<bool>& flag;
		~AutoCaptureGuard() { flag.store(false); }
	} guard{ m_isAutoCapturing };

	if (doPeriodic)
	{
		m_lastAutoLog = now;
		m_lastLimitCheck = now;

		uint64_t prevRss = 0;
		{
			std::lock_guard<std::mutex> lock(m_historyMutex);
			prevRss = m_prevRssBytes;
		}

		// OnMainTick already executes on the main thread, so marshal=false avoids any deadlock.
		MemorySnapshot snap = CaptureSnapshot(false);
		WriteCsvRow(snap);

		const int64_t rssDelta = (prevRss > 0)
			? (static_cast<int64_t>(snap.process.rssBytes) - static_cast<int64_t>(prevRss))
			: 0;
		const int warnMb = m_warnMbVar ? m_warnMbVar->GetValue() : 100;
		const bool spike = (warnMb > 0) && (rssDelta >= static_cast<int64_t>(warnMb) * 1024LL * 1024LL);

		if (spike || (m_consoleVar && m_consoleVar->GetValue()))
		{
			std::string topName = snap.resources.empty() ? "none" : snap.resources[0].name;
			int64_t topBytes = snap.resources.empty() ? 0 : snap.resources[0].bytes;

			console::Printf("memdiag", "%sRSS=%s (%s) | Anon=%s | Lua=%s | Unacc=%s | Ents=%llu | Cls=%llu | Scenes=%llu | TopLua=%s (%s)\n",
				spike ? "[SPIKE WARN] " : "",
				FormatMB(snap.process.rssBytes),
				FormatSignedMB(rssDelta),
				FormatMB(snap.process.anonRssBytes > 0 ? snap.process.anonRssBytes : snap.process.privateBytes),
				FormatMB(static_cast<uint64_t>(std::max<int64_t>(0, snap.totalLuaBytes))),
				FormatSignedMB(snap.unaccountedBytes),
				static_cast<unsigned long long>(snap.oneSync.totalEntities),
				static_cast<unsigned long long>(snap.oneSync.clientCount),
				static_cast<unsigned long long>(snap.oneSync.sceneCount),
				topName,
				FormatMB(static_cast<uint64_t>(std::max<int64_t>(0, topBytes))));
		}

		CheckAutoDump(&snap, true);
	}
	else if (doLimitCheck)
	{
		m_lastLimitCheck = now;
		CheckAutoDump(nullptr, true);
	}
}
}
