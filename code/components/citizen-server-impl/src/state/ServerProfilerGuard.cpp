#include <StdInc.h>

#include <state/ServerProfilerGuard.h>
#include <state/ServerMemoryDiagnostics.h>

#include <Profiler.h>
#include <ResourceManager.h>
#include <VFSManager.h>

#include <algorithm>
#include <charconv>
#include <string_view>
#include <vector>

namespace fx
{
namespace
{
bool ParseStrictInt64(std::string_view sv, int64_t& outVal)
{
	if (sv.empty())
	{
		return false;
	}

	const char* begin = sv.data();
	const char* end = begin + sv.size();
	auto [ptr, ec] = std::from_chars(begin, end, outVal);
	return ec == std::errc{} && ptr == end;
}

uint64_t ComputeAvailableBytes(const ProcessMemoryStats& stats)
{
	uint64_t cgroupAvail = UINT64_MAX;
	if ((stats.memoryLimitSource == "cgroup_v2" || stats.memoryLimitSource == "cgroup_v1") && stats.memoryLimitBytes > 0)
	{
		cgroupAvail = (stats.memoryLimitBytes > stats.cgroupUsageBytes)
			? (stats.memoryLimitBytes - stats.cgroupUsageBytes)
			: 0;
	}

	uint64_t hostAvail = (stats.hostAvailBytes > 0) ? stats.hostAvailBytes : UINT64_MAX;
	if (cgroupAvail == UINT64_MAX && hostAvail == UINT64_MAX)
	{
		if (stats.memoryLimitBytes > 0 && stats.rssBytes < stats.memoryLimitBytes)
		{
			return stats.memoryLimitBytes - stats.rssBytes;
		}
		return 0;
	}

	return (std::min)(cgroupAvail, hostAvail);
}

double ComputeUsedPct(const ProcessMemoryStats& stats)
{
	double maxPct = 0.0;

	if (stats.memoryLimitBytes > 0)
	{
		const uint64_t usedBytes = (stats.cgroupUsageBytes > 0) ? stats.cgroupUsageBytes : stats.rssBytes;
		maxPct = (static_cast<double>(usedBytes) / static_cast<double>(stats.memoryLimitBytes)) * 100.0;
	}

	if (stats.hostTotalBytes > 0 && stats.hostAvailBytes > 0 && stats.hostTotalBytes >= stats.hostAvailBytes)
	{
		const uint64_t hostUsed = stats.hostTotalBytes - stats.hostAvailBytes;
		const double hostPct = (static_cast<double>(hostUsed) / static_cast<double>(stats.hostTotalBytes)) * 100.0;
		maxPct = (std::max)(maxPct, hostPct);
	}

	return maxPct;
}
}

ServerProfilerGuard::~ServerProfilerGuard()
{
	m_stopThread.store(true);
	m_cv.notify_all();
	if (m_watchdogThread.joinable())
	{
		m_watchdogThread.join();
	}
}

void ServerProfilerGuard::AttachToObject(fx::ServerInstanceBase* instance)
{
	m_instance = instance;

	m_enabledVar = instance->AddVariable<bool>("sv_profiler_guard", ConVar_None, true);
	m_maxSecondsVar = instance->AddVariable<int>("sv_profiler_max_seconds", ConVar_None, 60);
	m_maxFramesVar = instance->AddVariable<int>("sv_profiler_max_frames", ConVar_None, 5000);
	m_maxEventsVar = instance->AddVariable<int>("sv_profiler_max_events", ConVar_None, 1500000);
	m_stopRamPctVar = instance->AddVariable<int>("sv_profiler_stop_ram_pct", ConVar_None, 75);
	m_saveMaxRamPctVar = instance->AddVariable<int>("sv_profiler_save_max_ram_pct", ConVar_None, 85);
	m_jsonMaxEventsVar = instance->AddVariable<int>("sv_profiler_json_max_events", ConVar_None, 100000);
	m_viewMaxFileMbVar = instance->AddVariable<int>("sv_profiler_view_max_file_mb", ConVar_None, 32);
	m_allowUnboundedVar = instance->AddVariable<bool>("sv_profiler_allow_unbounded", ConVar_None, false);

	// Register on the ServerInstance context so it shadows citizen-scripting-core's
	// default-context registration for console, RCON, txAdmin, and ExecuteCommand.
	m_profilerCmd = instance->AddCommand("profiler", [this](const ProgramArguments& args)
	{
		HandleProfilerCommand(args);
	});

	m_watchdogThread = std::thread([this]()
	{
		WatchdogLoop();
	});
}

void ServerProfilerGuard::ForwardProfilerCommand(const ProgramArguments& args) const
{
	std::vector<std::string> fwd;
	fwd.reserve(args.Count() + 1);
	fwd.emplace_back("profiler");
	for (size_t i = 0; i < args.Count(); ++i)
	{
		fwd.emplace_back(args[i]);
	}

	console::GetDefaultContext()->ExecuteSingleCommandDirect(ProgramArguments{ fwd });
}

bool ServerProfilerGuard::CheckMemoryForRecording(std::string& outReason) const
{
	auto memDiag = m_instance ? m_instance->GetComponent<fx::ServerMemoryDiagnostics>() : nullptr;
	if (!memDiag.GetRef())
	{
		return true;
	}

	const int stopPct = m_stopRamPctVar ? m_stopRamPctVar->GetValue() : 75;
	if (stopPct <= 0)
	{
		return true;
	}

	const ProcessMemoryStats stats = memDiag->CollectProcessStats();
	const double usedPct = ComputeUsedPct(stats);
	if (usedPct >= static_cast<double>(stopPct))
	{
		outReason = fmt::sprintf("RAM usage %.1f%% >= %d%% (sv_profiler_stop_ram_pct)", usedPct, stopPct);
		return false;
	}

	return true;
}

bool ServerProfilerGuard::CheckMemoryForExport(size_t eventCount, bool isJsonOrView, std::string& outReason) const
{
	auto memDiag = m_instance ? m_instance->GetComponent<fx::ServerMemoryDiagnostics>() : nullptr;
	if (!memDiag.GetRef())
	{
		return true;
	}

	const ProcessMemoryStats stats = memDiag->CollectProcessStats();
	const int maxPct = m_saveMaxRamPctVar ? m_saveMaxRamPctVar->GetValue() : 85;
	const double usedPct = ComputeUsedPct(stats);
	if (maxPct > 0 && usedPct >= static_cast<double>(maxPct))
	{
		outReason = fmt::sprintf("RAM usage %.1f%% >= %d%% (sv_profiler_save_max_ram_pct)", usedPct, maxPct);
		return false;
	}

	const uint64_t availBytes = ComputeAvailableBytes(stats);
	if (availBytes == 0 && stats.memoryLimitBytes == 0 && stats.hostTotalBytes == 0)
	{
		return true;
	}

	// Binary save allocates ConvertToStorage (~256 B/event); JSON/view builds nlohmann::json DOM + dump string (~2 KB/event).
	const uint64_t perEventEstimate = isJsonOrView ? 2048ULL : 256ULL;
	const uint64_t marginBytes = isJsonOrView ? (512ULL * 1024ULL * 1024ULL) : (256ULL * 1024ULL * 1024ULL);
	const uint64_t requiredBytes = (static_cast<uint64_t>(eventCount) * perEventEstimate * (isJsonOrView ? 1ULL : 2ULL)) + marginBytes;

	if (availBytes < requiredBytes)
	{
		outReason = fmt::sprintf("insufficient free RAM (available %.1f MB < required ~%.1f MB for %zu events)",
			static_cast<double>(availBytes) / (1024.0 * 1024.0),
			static_cast<double>(requiredBytes) / (1024.0 * 1024.0),
			eventCount);
		return false;
	}

	return true;
}

bool ServerProfilerGuard::CheckMemoryForViewFile(uint64_t fileBytes, std::string& outReason) const
{
	auto memDiag = m_instance ? m_instance->GetComponent<fx::ServerMemoryDiagnostics>() : nullptr;
	if (!memDiag.GetRef())
	{
		return true;
	}

	const ProcessMemoryStats stats = memDiag->CollectProcessStats();
	const int maxPct = m_saveMaxRamPctVar ? m_saveMaxRamPctVar->GetValue() : 85;
	const double usedPct = ComputeUsedPct(stats);
	if (maxPct > 0 && usedPct >= static_cast<double>(maxPct))
	{
		outReason = fmt::sprintf("RAM usage %.1f%% >= %d%% (sv_profiler_save_max_ram_pct)", usedPct, maxPct);
		return false;
	}

	const uint64_t availBytes = ComputeAvailableBytes(stats);
	if (availBytes == 0 && stats.memoryLimitBytes == 0 && stats.hostTotalBytes == 0)
	{
		return true;
	}

	// view <file> loads raw msgpack + unpacked ProfilerRecording + nlohmann::json DOM + cached lastProfile.
	const uint64_t requiredBytes = (fileBytes * 12ULL) + (256ULL * 1024ULL * 1024ULL);
	if (availBytes < requiredBytes)
	{
		outReason = fmt::sprintf("insufficient free RAM (available %.1f MB < required ~%.1f MB to open %.1f MB profile)",
			static_cast<double>(availBytes) / (1024.0 * 1024.0),
			static_cast<double>(requiredBytes) / (1024.0 * 1024.0),
			static_cast<double>(fileBytes) / (1024.0 * 1024.0));
		return false;
	}

	return true;
}

void ServerProfilerGuard::HandleProfilerCommand(const ProgramArguments& args)
{
	if (!m_enabledVar || !m_enabledVar->GetValue() || args.Count() == 0)
	{
		ForwardProfilerCommand(args);
		return;
	}

	auto resman = m_instance ? m_instance->GetComponent<fx::ResourceManager>() : nullptr;
	auto profiler = resman.GetRef() ? resman->GetComponent<fx::ProfilerComponent>() : nullptr;
	if (!profiler.GetRef())
	{
		ForwardProfilerCommand(args);
		return;
	}

	const std::string& sub = args[0];
	const int maxFrames = m_maxFramesVar ? m_maxFramesVar->GetValue() : 5000;
	const int maxSec = m_maxSecondsVar ? m_maxSecondsVar->GetValue() : 60;
	const int maxEvents = m_maxEventsVar ? m_maxEventsVar->GetValue() : 1500000;
	const int stopPct = m_stopRamPctVar ? m_stopRamPctVar->GetValue() : 75;

	if (sub == "record")
	{
		if (args.Count() < 2)
		{
			ForwardProfilerCommand(args);
			return;
		}

		const std::string& arg1 = args[1];
		if (arg1 == "stop")
		{
			ForwardProfilerCommand(args);
			return;
		}

		if (profiler->IsRecording())
		{
			ForwardProfilerCommand(args);
			return;
		}

		std::string reason;
		if (!CheckMemoryForRecording(reason))
		{
			console::PrintError("profiler_guard", "Refusing to start profiler recording: %s.\n", reason);
			return;
		}

		if (arg1 == "start")
		{
			if (!m_allowUnboundedVar || !m_allowUnboundedVar->GetValue())
			{
				console::Printf("profiler_guard", "Recording started with safety auto-stop (%ds / %d events / %d%% RAM).\n",
					maxSec, maxEvents, stopPct);
			}
			m_sessionGen.fetch_add(1, std::memory_order_relaxed);
			ForwardProfilerCommand(args);
			return;
		}

		int64_t frames = 0;
		if (!ParseStrictInt64(arg1, frames))
		{
			console::PrintError("profiler_guard", "Invalid frame count '%s'. Expected 'start', 'stop', or positive integer (1..%d).\n",
				arg1, maxFrames > 0 ? maxFrames : 5000);
			return;
		}

		if (frames <= 0)
		{
			console::PrintError("profiler_guard", "Frame count must be >= 1 (0/negative causes infinite recording in FXServer).\n");
			return;
		}

		if (maxFrames > 0 && frames > maxFrames)
		{
			console::PrintError("profiler_guard", "Requested %lld frames exceeds sv_profiler_max_frames (%d). Use a smaller count.\n",
				static_cast<long long>(frames), maxFrames);
			return;
		}

		m_sessionGen.fetch_add(1, std::memory_order_relaxed);
		ForwardProfilerCommand(args);
		return;
	}

	if (sub == "resource")
	{
		if (args.Count() < 2)
		{
			ForwardProfilerCommand(args);
			return;
		}

		if (args[1] == "stop")
		{
			ForwardProfilerCommand(args);
			return;
		}

		if (profiler->IsRecording())
		{
			ForwardProfilerCommand(args);
			return;
		}

		std::string reason;
		if (!CheckMemoryForRecording(reason))
		{
			console::PrintError("profiler_guard", "Refusing to start script profiler: %s.\n", reason);
			return;
		}

		if (args.Count() == 2)
		{
			if (m_allowUnboundedVar && m_allowUnboundedVar->GetValue())
			{
				console::Printf("profiler_guard", "Script recording started with safety auto-stop (%ds / %d events / %d%% RAM).\n",
					maxSec, maxEvents, stopPct);
				m_sessionGen.fetch_add(1, std::memory_order_relaxed);
				ForwardProfilerCommand(args);
				return;
			}

			const int capped = (maxFrames > 0) ? (std::min)(maxFrames, 1000) : 1000;
			console::Printf("profiler_guard", "No frame count specified for 'profiler resource %s'; capping to %d frames.\n",
				args[1], capped);
			m_sessionGen.fetch_add(1, std::memory_order_relaxed);
			ForwardProfilerCommand(ProgramArguments{ "resource", args[1], std::to_string(capped) });
			return;
		}

		int64_t frames = 0;
		if (!ParseStrictInt64(args[2], frames))
		{
			console::PrintError("profiler_guard", "Invalid frame count '%s' for 'profiler resource'.\n", args[2]);
			return;
		}

		if (frames <= 0)
		{
			console::PrintError("profiler_guard", "Frame count must be >= 1 (0/negative causes infinite recording in FXServer).\n");
			return;
		}

		if (maxFrames > 0 && frames > maxFrames)
		{
			console::PrintError("profiler_guard", "Requested %lld frames exceeds sv_profiler_max_frames (%d).\n",
				static_cast<long long>(frames), maxFrames);
			return;
		}

		m_sessionGen.fetch_add(1, std::memory_order_relaxed);
		ForwardProfilerCommand(args);
		return;
	}

	if (sub == "save" || sub == "saveJSON" || sub == "dump" || (sub == "view" && args.Count() == 1))
	{
		if (profiler->IsRecording())
		{
			console::PrintError("profiler_guard", "Refusing 'profiler %s' while recording is still active. Run 'profiler record stop' first.\n", sub);
			return;
		}

		const size_t eventCount = profiler->Get().size();
		if (sub == "dump" && eventCount > 25000)
		{
			console::PrintError("profiler_guard", "Refusing 'profiler dump' for %zu events (> 25000). Use binary 'profiler save <file>' instead.\n", eventCount);
			return;
		}

		const bool isJsonOrView = (sub == "saveJSON" || sub == "view");
		const int jsonMaxEvents = m_jsonMaxEventsVar ? m_jsonMaxEventsVar->GetValue() : 100000;
		if (isJsonOrView && jsonMaxEvents > 0 && eventCount > static_cast<size_t>(jsonMaxEvents))
		{
			console::PrintError("profiler_guard", "Refusing 'profiler %s' with %zu events (limit %d via sv_profiler_json_max_events). Use binary 'profiler save <file>' instead.\n",
				sub, eventCount, jsonMaxEvents);
			return;
		}

		std::string reason;
		if (!CheckMemoryForExport(eventCount, isJsonOrView, reason))
		{
			console::PrintError("profiler_guard", "Refusing 'profiler %s' to prevent OOM: %s.\n", sub, reason);
			return;
		}

		ForwardProfilerCommand(args);
		return;
	}

	if (sub == "view" && args.Count() >= 2)
	{
		const std::string& path = args[1];
		auto stream = vfs::OpenRead(path);
		if (stream.GetRef())
		{
			const uint64_t fileBytes = stream->GetLength();
			const int maxFileMb = m_viewMaxFileMbVar ? m_viewMaxFileMbVar->GetValue() : 32;
			if (maxFileMb > 0 && fileBytes > static_cast<uint64_t>(maxFileMb) * 1024ULL * 1024ULL)
			{
				console::PrintError("profiler_guard", "Refusing 'profiler view %s' (%.2f MB > limit %d MB via sv_profiler_view_max_file_mb).\n",
					path, static_cast<double>(fileBytes) / (1024.0 * 1024.0), maxFileMb);
				return;
			}

			std::string reason;
			if (!CheckMemoryForViewFile(fileBytes, reason))
			{
				console::PrintError("profiler_guard", "Refusing 'profiler view %s' to prevent OOM: %s.\n", path, reason);
				return;
			}
		}

		ForwardProfilerCommand(args);
		return;
	}

	ForwardProfilerCommand(args);
}

void ServerProfilerGuard::WatchdogLoop()
{
	bool wasRecording = false;
	bool stopIssuedForSession = false;
	uint64_t lastSeenSession = m_sessionGen.load(std::memory_order_relaxed);
	size_t prevEventCount = 0;
	std::chrono::steady_clock::time_point recordStart{};

	while (!m_stopThread.load())
	{
		{
			std::unique_lock<std::mutex> lock(m_cvMutex);
			m_cv.wait_for(lock, std::chrono::milliseconds(500), [this]()
			{
				return m_stopThread.load();
			});
		}

		if (m_stopThread.load())
		{
			break;
		}

		if (!m_enabledVar || !m_enabledVar->GetValue())
		{
			wasRecording = false;
			stopIssuedForSession = false;
			prevEventCount = 0;
			continue;
		}

		auto resman = m_instance ? m_instance->GetComponent<fx::ResourceManager>() : nullptr;
		auto profiler = resman.GetRef() ? resman->GetComponent<fx::ProfilerComponent>() : nullptr;
		if (!profiler.GetRef())
		{
			continue;
		}

		const bool isRecording = profiler->IsRecording();
		if (!isRecording)
		{
			wasRecording = false;
			stopIssuedForSession = false;
			prevEventCount = 0;
			continue;
		}

		const size_t eventCount = profiler->Get().size();
		const uint64_t curSession = m_sessionGen.load(std::memory_order_relaxed);
		const auto now = std::chrono::steady_clock::now();
		if (!wasRecording || curSession != lastSeenSession || eventCount < prevEventCount)
		{
			wasRecording = true;
			stopIssuedForSession = false;
			lastSeenSession = curSession;
			recordStart = now;
		}
		prevEventCount = eventCount;

		if (stopIssuedForSession)
		{
			continue;
		}

		std::string stopReason;

		const int maxSec = m_maxSecondsVar ? m_maxSecondsVar->GetValue() : 60;
		if (maxSec > 0)
		{
			const auto elapsedSec = std::chrono::duration_cast<std::chrono::seconds>(now - recordStart).count();
			if (elapsedSec >= maxSec)
			{
				stopReason = fmt::sprintf("duration %llds >= %ds (sv_profiler_max_seconds)", static_cast<long long>(elapsedSec), maxSec);
			}
		}

		if (stopReason.empty())
		{
			const int maxEvents = m_maxEventsVar ? m_maxEventsVar->GetValue() : 1500000;
			if (maxEvents > 0 && eventCount >= static_cast<size_t>(maxEvents))
			{
				stopReason = fmt::sprintf("event count %zu >= %d (sv_profiler_max_events)", eventCount, maxEvents);
			}
		}

		if (stopReason.empty())
		{
			std::string ramReason;
			if (!CheckMemoryForRecording(ramReason))
			{
				stopReason = ramReason;
			}
		}

		if (!stopReason.empty())
		{
			stopIssuedForSession = true;
			console::Printf("profiler_guard", "[AUTO-STOP] Stopping profiler (%zu events): %s\n", eventCount, stopReason);

			if (profiler->IsScriptRecording())
			{
				profiler->ScriptStopRecording();
			}
			else
			{
				profiler->StopRecording();
			}
		}
	}
}
}
