#include <StdInc.h>

#include <state/ServerResourceMonitor.h>

#include <ResourceManager.h>
#include <ResourceScriptingComponent.h>

#include <algorithm>
#include <charconv>
#include <ctime>
#include <filesystem>
#include <fstream>

namespace fx
{
namespace
{
struct ActiveFrame
{
	fx::Resource* resource = nullptr;
	std::chrono::steady_clock::time_point start{};
	std::chrono::steady_clock::time_point resume{};
	int64_t selfUs = 0;
};

thread_local std::vector<ActiveFrame> t_activeStack;

std::string FormatTimestampNow()
{
	std::time_t t = std::time(nullptr);
	std::tm tmBuf{};
#ifdef _WIN32
	localtime_s(&tmBuf, &t);
#else
	localtime_r(&t, &tmBuf);
#endif
	char buf[32]{};
	std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmBuf);
	return std::string(buf);
}

std::string FormatMemory(int64_t bytes)
{
	if (bytes < 0)
	{
		return "-";
	}

	const double kb = static_cast<double>(bytes) / 1024.0;
	if (kb < 1024.0)
	{
		return fmt::sprintf("%.0f KiB", kb);
	}

	return fmt::sprintf("%.2f MiB", kb / 1024.0);
}

int64_t ReadResourceLuaMemory(const fwRefContainer<fx::Resource>& resource)
{
	auto scripting = resource->GetComponent<fx::ResourceScriptingComponent>();
	if (!scripting.GetRef())
	{
		return -1;
	}

	int64_t totalBytes = 0;
	bool hasAny = false;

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
					totalBytes += rtBytes;
					hasAny = true;
				}
			}
		}
	});

	return hasAny ? totalBytes : -1;
}
}

ServerResourceMonitor::~ServerResourceMonitor()
{
	DisableHooks();

	m_stopWriter.store(true);
	m_writerCv.notify_all();
	if (m_writerThread.joinable())
	{
		m_writerThread.join();
	}
}

void ServerResourceMonitor::AttachToObject(fx::ServerInstanceBase* instance)
{
	m_instance = instance;

	m_enabledVar = instance->AddVariable<bool>("sv_resmon_enabled", ConVar_None, false);
	m_fileVar = instance->AddVariable<std::string>("sv_resmon_file", ConVar_None, "resmon.txt");
	m_intervalMsVar = instance->AddVariable<int>("sv_resmon_interval_ms", ConVar_None, 1000);
	m_topVar = instance->AddVariable<int>("sv_resmon_top", ConVar_None, 35);
	m_windowVar = instance->AddVariable<int>("sv_resmon_window", ConVar_None, 64);
	m_consoleVar = instance->AddVariable<bool>("sv_resmon_console", ConVar_None, false);

	m_cmd = instance->AddCommand("sv_resmon", [this](const ProgramArguments& args)
	{
		HandleCommand(args);
	});

	m_writerThread = std::thread([this]()
	{
		WriterLoop();
	});

	auto resman = instance->GetComponent<fx::ResourceManager>();
	if (resman.GetRef())
	{
		auto defuser = std::make_shared<bool>(false);
		m_globalHooks.emplace_back(defuser, resman->OnTick, [this]()
		{
			OnTickBegin();
		}, INT32_MIN);

		m_globalHooks.emplace_back(defuser, resman->OnTick, [this]()
		{
			OnTickEnd();
		}, INT32_MAX);
	}
}

void ServerResourceMonitor::HandleCommand(const ProgramArguments& args)
{
	if (args.Count() == 0)
	{
		if (!m_enabledVar || !m_enabledVar->GetValue())
		{
			console::Printf("resmon", "sv_resmon is disabled. Use 'sv_resmon start' (or 'set sv_resmon_enabled 1') to write %s.\n",
				m_fileVar ? m_fileVar->GetValue() : "resmon.txt");
			return;
		}

		std::lock_guard<std::mutex> lock(m_reportMutex);
		if (m_lastReportText.empty())
		{
			console::Printf("resmon", "Collecting initial samples...\n");
		}
		else
		{
			console::Printf("resmon", "%s\n", m_lastReportText);
		}
		return;
	}

	const std::string& sub = args[0];
	if (sub == "start" || sub == "on" || sub == "1")
	{
		if (m_enabledVar)
		{
			m_enabledVar->GetHelper()->SetValue("1");
		}
		console::Printf("resmon", "Server resmon enabled -> writing to '%s' every %d ms.\n",
			m_fileVar ? m_fileVar->GetValue() : "resmon.txt",
			m_intervalMsVar ? (std::max)(250, m_intervalMsVar->GetValue()) : 1000);
		return;
	}

	if (sub == "stop" || sub == "off" || sub == "0")
	{
		if (m_enabledVar)
		{
			m_enabledVar->GetHelper()->SetValue("0");
		}
		console::Printf("resmon", "Server resmon stopped.\n");
		return;
	}

	if (sub == "dump")
	{
		if (!m_enabledVar || !m_enabledVar->GetValue())
		{
			console::Printf("resmon", "sv_resmon is not running. Start it with 'sv_resmon start' first.\n");
			return;
		}

		if (args.Count() >= 2)
		{
			std::lock_guard<std::mutex> lock(m_dumpPathMutex);
			m_dumpOverridePath = args[1];
		}
		m_forceDump.store(true);
		m_printConsoleOnce.store(true);
		return;
	}

	if (sub == "top" && args.Count() >= 2 && m_topVar)
	{
		int val = 0;
		auto [ptr, ec] = std::from_chars(args[1].data(), args[1].data() + args[1].size(), val);
		if (ec == std::errc{} && ptr == args[1].data() + args[1].size() && val >= 0)
		{
			m_topVar->GetHelper()->SetValue(std::to_string(val));
			console::Printf("resmon", "sv_resmon_top set to %d.\n", val);
			return;
		}
	}

	console::Printf("resmon", "Usage: sv_resmon [start|stop|dump [file.txt]|top <N>]\n");
}

void ServerResourceMonitor::EnableHooks()
{
	if (m_hooksActive || !m_instance)
	{
		return;
	}

	auto resman = m_instance->GetComponent<fx::ResourceManager>();
	if (!resman.GetRef())
	{
		return;
	}

	m_resHooks.clear();
	m_resDefusers.clear();
	m_metrics.clear();
	{
		std::lock_guard<std::mutex> lock(m_pendingMutex);
		m_pending.clear();
	}
	m_frameDeltaSamplesUs.clear();
	m_frameDeltaSumUs = 0;
	m_scriptTickSamplesUs.clear();
	m_scriptTickSumUs = 0;
	m_hasLastTick = false;
	m_lastReportTime = {};

	resman->ForAllResources([this](const fwRefContainer<fx::Resource>& resource)
	{
		if (resource.GetRef())
		{
			HookResource(resource.GetRef());
		}
	});

	auto defuser = std::make_shared<bool>(false);
	m_globalHooks.emplace_back(defuser, fx::Resource::OnInitializeInstance, [this](fx::Resource* resource)
	{
		if (m_hooksActive && resource)
		{
			HookResource(resource);
		}
	});

	m_hooksActive = true;
	m_enabledAtomic.store(true, std::memory_order_release);
}

void ServerResourceMonitor::DisableHooks()
{
	m_enabledAtomic.store(false, std::memory_order_release);
	if (!m_hooksActive)
	{
		return;
	}

	m_hooksActive = false;

	// Remove the OnInitializeInstance hook (keep the first two persistent OnTick hooks).
	while (m_globalHooks.size() > 2)
	{
		m_globalHooks.pop_back();
	}

	m_resHooks.clear();
	m_resDefusers.clear();
	m_metrics.clear();
	{
		std::lock_guard<std::mutex> lock(m_pendingMutex);
		m_pending.clear();
	}
	m_frameDeltaSamplesUs.clear();
	m_frameDeltaSumUs = 0;
	m_scriptTickSamplesUs.clear();
	m_scriptTickSumUs = 0;
}

void ServerResourceMonitor::HookResource(fx::Resource* resource)
{
	if (m_resHooks.find(resource) != m_resHooks.end())
	{
		return;
	}

	auto defuser = std::make_shared<bool>(false);
	m_resDefusers[resource] = defuser;
	auto& hooks = m_resHooks[resource];

	hooks.emplace_back(defuser, resource->OnRemove, [this, resource, defuser]()
	{
		*defuser = true;
		auto* resHooksPtr = &m_resHooks;
		fx::Resource* resPtr = resource;
		m_metrics.erase(resPtr);
		{
			std::lock_guard<std::mutex> lock(m_pendingMutex);
			m_pending.erase(resPtr);
		}
		m_resDefusers.erase(resPtr);
		// Erase list last because it destroys this callback's closure.
		resHooksPtr->erase(resPtr);
	});

	hooks.emplace_back(defuser, resource->OnStart, [this, resource]()
	{
		RollingMetric m;
		m.name = resource->GetName();
		m_metrics[resource] = std::move(m);
	});

	hooks.emplace_back(defuser, resource->OnStop, [this, resource]()
	{
		m_metrics.erase(resource);
		std::lock_guard<std::mutex> lock(m_pendingMutex);
		m_pending.erase(resource);
	});

	if (resource->GetState() == fx::ResourceState::Started)
	{
		RollingMetric m;
		m.name = resource->GetName();
		m_metrics[resource] = std::move(m);
	}

	hooks.emplace_back(defuser, resource->OnActivate, [this, resource]()
	{
		OnResourceActivate(resource);
	}, -99999999);

	hooks.emplace_back(defuser, resource->OnDeactivate, [this, resource]()
	{
		OnResourceDeactivate(resource);
	}, 99999999);
}

void ServerResourceMonitor::OnResourceActivate(fx::Resource* resource)
{
	if (!m_enabledAtomic.load(std::memory_order_relaxed))
	{
		return;
	}

	const auto now = std::chrono::steady_clock::now();
	if (!t_activeStack.empty())
	{
		auto& top = t_activeStack.back();
		if (top.resume.time_since_epoch().count() != 0)
		{
			top.selfUs += std::chrono::duration_cast<std::chrono::microseconds>(now - top.resume).count();
			top.resume = {};
		}
	}

	if (t_activeStack.capacity() < 16)
	{
		t_activeStack.reserve(16);
	}
	t_activeStack.push_back(ActiveFrame{ resource, now, now, 0 });
}

void ServerResourceMonitor::OnResourceDeactivate(fx::Resource* resource)
{
	if (!m_enabledAtomic.load(std::memory_order_relaxed) || t_activeStack.empty())
	{
		return;
	}

	const auto now = std::chrono::steady_clock::now();

	size_t matchIdx = t_activeStack.size();
	for (size_t i = t_activeStack.size(); i-- > 0;)
	{
		if (t_activeStack[i].resource == resource)
		{
			matchIdx = i;
			break;
		}
	}

	if (matchIdx == t_activeStack.size())
	{
		return;
	}

	// Unwind safely if an inner frame missed deactivation.
	while (t_activeStack.size() > matchIdx)
	{
		ActiveFrame frame = t_activeStack.back();
		t_activeStack.pop_back();

		if (frame.resume.time_since_epoch().count() != 0)
		{
			frame.selfUs += std::chrono::duration_cast<std::chrono::microseconds>(now - frame.resume).count();
		}

		const int64_t totalUs = std::chrono::duration_cast<std::chrono::microseconds>(now - frame.start).count();
		bool stillActiveOnStack = false;
		for (const auto& remaining : t_activeStack)
		{
			if (remaining.resource == frame.resource)
			{
				stillActiveOnStack = true;
				break;
			}
		}

		if (std::this_thread::get_id() == m_mainThreadId)
		{
			auto& p = m_pending[frame.resource];
			p.selfUs += frame.selfUs;
			if (!stillActiveOnStack)
			{
				p.inclUs += totalUs;
			}
		}
		else
		{
			std::lock_guard<std::mutex> lock(m_pendingMutex);
			auto& p = m_pending[frame.resource];
			p.selfUs += frame.selfUs;
			if (!stillActiveOnStack)
			{
				p.inclUs += totalUs;
			}
		}
	}

	if (!t_activeStack.empty())
	{
		t_activeStack.back().resume = now;
	}
}

void ServerResourceMonitor::OnTickBegin()
{
	m_mainThreadId = std::this_thread::get_id();

	const bool wantEnabled = m_enabledVar && m_enabledVar->GetValue();
	if (wantEnabled && !m_hooksActive)
	{
		EnableHooks();
	}
	else if (!wantEnabled && m_hooksActive)
	{
		DisableHooks();
		return;
	}

	if (!m_hooksActive)
	{
		return;
	}

	const auto now = std::chrono::steady_clock::now();
	m_curTickBegin = now;

	if (m_hasLastTick)
	{
		const int64_t deltaUs = std::chrono::duration_cast<std::chrono::microseconds>(now - m_lastTickBegin).count();
		const int window = m_windowVar ? (std::clamp)(m_windowVar->GetValue(), 8, 512) : 64;
		m_frameDeltaSamplesUs.push_back(deltaUs);
		m_frameDeltaSumUs += deltaUs;
		while (static_cast<int>(m_frameDeltaSamplesUs.size()) > window)
		{
			m_frameDeltaSumUs -= m_frameDeltaSamplesUs.front();
			m_frameDeltaSamplesUs.pop_front();
		}
	}

	m_lastTickBegin = now;
	m_hasLastTick = true;
}

void ServerResourceMonitor::OnTickEnd()
{
	if (!m_hooksActive)
	{
		return;
	}

	const auto now = std::chrono::steady_clock::now();
	const int window = m_windowVar ? (std::clamp)(m_windowVar->GetValue(), 8, 512) : 64;

	const int64_t scriptUs = std::chrono::duration_cast<std::chrono::microseconds>(now - m_curTickBegin).count();
	m_scriptTickSamplesUs.push_back(scriptUs);
	m_scriptTickSumUs += scriptUs;
	while (static_cast<int>(m_scriptTickSamplesUs.size()) > window)
	{
		m_scriptTickSumUs -= m_scriptTickSamplesUs.front();
		m_scriptTickSamplesUs.pop_front();
	}

	std::unordered_map<fx::Resource*, PendingTime> tickPending;
	{
		std::lock_guard<std::mutex> lock(m_pendingMutex);
		tickPending.swap(m_pending);
	}

	for (auto& [res, metric] : m_metrics)
	{
		int64_t selfUs = 0;
		int64_t inclUs = 0;
		if (auto it = tickPending.find(res); it != tickPending.end())
		{
			selfUs = it->second.selfUs;
			inclUs = it->second.inclUs;
		}

		metric.selfSamplesUs.push_back(selfUs);
		metric.selfSumUs += selfUs;
		while (static_cast<int>(metric.selfSamplesUs.size()) > window)
		{
			metric.selfSumUs -= metric.selfSamplesUs.front();
			metric.selfSamplesUs.pop_front();
		}

		metric.inclSamplesUs.push_back(inclUs);
		metric.inclSumUs += inclUs;
		while (static_cast<int>(metric.inclSamplesUs.size()) > window)
		{
			metric.inclSumUs -= metric.inclSamplesUs.front();
			metric.inclSamplesUs.pop_front();
		}
	}

	const int intervalMs = m_intervalMsVar ? (std::max)(250, m_intervalMsVar->GetValue()) : 1000;
	const bool forced = m_forceDump.exchange(false);
	const bool intervalDue = (m_lastReportTime.time_since_epoch().count() == 0) ||
		(std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastReportTime).count() >= intervalMs);

	if (!forced && !intervalDue)
	{
		return;
	}

	m_lastReportTime = now;
	std::string report = BuildTextReport(true);

	{
		std::lock_guard<std::mutex> lock(m_reportMutex);
		m_lastReportText = report;
	}

	if ((m_consoleVar && m_consoleVar->GetValue()) || m_printConsoleOnce.exchange(false))
	{
		console::Printf("resmon", "%s\n", report);
	}

	std::string outPath = m_fileVar ? m_fileVar->GetValue() : "resmon.txt";
	if (forced)
	{
		std::lock_guard<std::mutex> lock(m_dumpPathMutex);
		if (!m_dumpOverridePath.empty())
		{
			outPath = m_dumpOverridePath;
			m_dumpOverridePath.clear();
		}
	}

	if (!outPath.empty())
	{
		QueueWrite(std::move(report), std::move(outPath));
	}
}

std::string ServerResourceMonitor::BuildTextReport(bool fetchMemory)
{
	auto resman = m_instance ? m_instance->GetComponent<fx::ResourceManager>() : nullptr;
	if (fetchMemory && resman.GetRef())
	{
		resman->ForAllResources([this](const fwRefContainer<fx::Resource>& resource)
		{
			if (!resource.GetRef() || resource->GetState() != fx::ResourceState::Started)
			{
				return;
			}

			if (auto it = m_metrics.find(resource.GetRef()); it != m_metrics.end())
			{
				it->second.memoryBytes = ReadResourceLuaMemory(resource);
			}
		});
	}

	struct Row
	{
		std::string name;
		double avgSelfMs = 0.0;
		double peakSelfMs = 0.0;
		double avgInclMs = 0.0;
		double tickPct = 0.0;
		int64_t memBytes = -1;
	};

	const double avgFrameMs = m_frameDeltaSamplesUs.empty()
		? 0.0
		: (static_cast<double>(m_frameDeltaSumUs) / static_cast<double>(m_frameDeltaSamplesUs.size())) / 1000.0;
	const double avgScriptMs = m_scriptTickSamplesUs.empty()
		? 0.0
		: (static_cast<double>(m_scriptTickSumUs) / static_cast<double>(m_scriptTickSamplesUs.size())) / 1000.0;
	const double tps = (avgFrameMs > 0.001) ? (1000.0 / avgFrameMs) : 0.0;

	std::vector<Row> rows;
	rows.reserve(m_metrics.size());

	for (const auto& [res, metric] : m_metrics)
	{
		if (metric.selfSamplesUs.empty())
		{
			continue;
		}

		const double sampleCount = static_cast<double>(metric.selfSamplesUs.size());
		const double avgSelfMs = (static_cast<double>(metric.selfSumUs) / sampleCount) / 1000.0;
		const double avgInclMs = (static_cast<double>(metric.inclSumUs) / sampleCount) / 1000.0;

		int64_t peakUs = 0;
		for (int64_t sample : metric.selfSamplesUs)
		{
			if (sample > peakUs)
			{
				peakUs = sample;
			}
		}

		Row r;
		r.name = metric.name;
		r.avgSelfMs = avgSelfMs;
		r.peakSelfMs = static_cast<double>(peakUs) / 1000.0;
		r.avgInclMs = avgInclMs;
		r.tickPct = (avgFrameMs > 0.001) ? ((avgSelfMs / avgFrameMs) * 100.0) : 0.0;
		r.memBytes = metric.memoryBytes;
		rows.push_back(std::move(r));
	}

	std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b)
	{
		if (a.avgSelfMs != b.avgSelfMs)
		{
			return a.avgSelfMs > b.avgSelfMs;
		}
		if (a.peakSelfMs != b.peakSelfMs)
		{
			return a.peakSelfMs > b.peakSelfMs;
		}
		return a.name < b.name;
	});

	const size_t totalResources = rows.size();
	const int topLimit = m_topVar ? m_topVar->GetValue() : 35;
	if (topLimit > 0 && rows.size() > static_cast<size_t>(topLimit))
	{
		rows.resize(static_cast<size_t>(topLimit));
	}

	std::string out;
	out.reserve(4096);
	out += fmt::sprintf(
		"BetterLife Server Resmon | %s | Frame: %.2f ms (%.1f TPS) | Script Tick: %.2f ms | Resources: %zu (showing %zu)\n",
		FormatTimestampNow(),
		avgFrameMs,
		tps,
		avgScriptMs,
		totalResources,
		rows.size());
	out += "----------------------------------------------------------------------------------------------------\n";
	out += fmt::sprintf("%-36s | %9s | %9s | %9s | %7s | %12s\n",
		"Resource", "Avg Self", "Peak Self", "Avg Incl", "Tick %", "Lua Mem");
	out += "----------------------------------------------------------------------------------------------------\n";

	const double totalScriptPct = (avgFrameMs > 0.001) ? ((avgScriptMs / avgFrameMs) * 100.0) : 0.0;
	out += fmt::sprintf("%-36s | %6.2f ms | %9s | %9s | %6.1f%% | %12s\n",
		"[Total Script Tick]", avgScriptMs, "-", "-", totalScriptPct, "-");

	for (const auto& r : rows)
	{
		std::string displayName = r.name;
		if (displayName.size() > 36)
		{
			displayName.resize(33);
			displayName += "...";
		}

		out += fmt::sprintf("%-36s | %6.2f ms | %6.2f ms | %6.2f ms | %6.1f%% | %12s\n",
			displayName,
			r.avgSelfMs,
			r.peakSelfMs,
			r.avgInclMs,
			r.tickPct,
			FormatMemory(r.memBytes));
	}

	return out;
}

void ServerResourceMonitor::QueueWrite(std::string content, std::string path)
{
	{
		std::lock_guard<std::mutex> lock(m_writerMutex);
		m_pendingWriteText = std::move(content);
		m_pendingWritePath = std::move(path);
		m_hasPendingWrite = true;
	}
	m_writerCv.notify_one();
}

void ServerResourceMonitor::WriterLoop()
{
	while (!m_stopWriter.load())
	{
		std::string text;
		std::string path;

		{
			std::unique_lock<std::mutex> lock(m_writerMutex);
			m_writerCv.wait(lock, [this]()
			{
				return m_stopWriter.load() || m_hasPendingWrite;
			});

			if (m_stopWriter.load())
			{
				break;
			}

			text = std::move(m_pendingWriteText);
			path = std::move(m_pendingWritePath);
			m_hasPendingWrite = false;
		}

		std::error_code ec;
		std::filesystem::path targetPath(path);
		if (targetPath.has_parent_path())
		{
			std::filesystem::create_directories(targetPath.parent_path(), ec);
		}

		std::filesystem::path tmpPath = targetPath;
		tmpPath += ".tmp";

		{
			std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
			if (!ofs.is_open())
			{
				continue;
			}
			ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
			ofs.flush();
			if (!ofs.good())
			{
				continue;
			}
		}

		std::filesystem::rename(tmpPath, targetPath, ec);
		if (ec)
		{
			// Windows fallback if target is momentarily locked by another reader.
			std::ofstream ofs(targetPath, std::ios::binary | std::ios::trunc);
			if (ofs.is_open())
			{
				ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
			}
			std::filesystem::remove(tmpPath, ec);
		}
	}
}
}
