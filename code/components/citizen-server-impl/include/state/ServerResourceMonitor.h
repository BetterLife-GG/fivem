#pragma once

#include <ServerInstanceBase.h>
#include <Resource.h>
#include <console/Console.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fx
{
class ServerResourceMonitor : public fwRefCountable, public fx::IAttached<fx::ServerInstanceBase>
{
public:
	ServerResourceMonitor() = default;
	virtual ~ServerResourceMonitor();

	virtual void AttachToObject(fx::ServerInstanceBase* instance) override;

private:
	struct AutoDisconnect
	{
		AutoDisconnect() = default;

		template<typename TEvent, typename TFunc>
		AutoDisconnect(const std::shared_ptr<bool>& defuser, TEvent& ev, TFunc&& func, int order = 0)
			: m_defuser(defuser)
		{
			auto cookie = ev.Connect(std::move(func), order);
			m_disconnect = [&ev, cookie]()
			{
				ev.Disconnect(cookie);
			};
		}

		~AutoDisconnect()
		{
			if (m_disconnect && (!m_defuser || !*m_defuser))
			{
				m_disconnect();
			}
		}

		AutoDisconnect(const AutoDisconnect&) = delete;
		AutoDisconnect& operator=(const AutoDisconnect&) = delete;
		AutoDisconnect(AutoDisconnect&&) = default;
		AutoDisconnect& operator=(AutoDisconnect&&) = default;

	private:
		std::function<void()> m_disconnect;
		std::shared_ptr<bool> m_defuser;
	};

	struct RollingMetric
	{
		std::string name;
		std::deque<int64_t> selfSamplesUs;
		std::deque<int64_t> inclSamplesUs;
		int64_t selfSumUs = 0;
		int64_t inclSumUs = 0;
		int64_t memoryBytes = -1;
	};

	struct PendingTime
	{
		int64_t selfUs = 0;
		int64_t inclUs = 0;
	};

	void HandleCommand(const ProgramArguments& args);
	void OnTickBegin();
	void OnTickEnd();
	void EnableHooks();
	void DisableHooks();
	void HookResource(fx::Resource* resource);
	void OnResourceActivate(fx::Resource* resource);
	void OnResourceDeactivate(fx::Resource* resource);
	std::string BuildTextReport(bool fetchMemory);
	void QueueWrite(std::string content, std::string path);
	void WriterLoop();

private:
	fx::ServerInstanceBase* m_instance = nullptr;

	std::shared_ptr<ConVar<bool>> m_enabledVar;
	std::shared_ptr<ConVar<std::string>> m_fileVar;
	std::shared_ptr<ConVar<int>> m_intervalMsVar;
	std::shared_ptr<ConVar<int>> m_topVar;
	std::shared_ptr<ConVar<int>> m_windowVar;
	std::shared_ptr<ConVar<bool>> m_consoleVar;

	std::shared_ptr<ConsoleCommand> m_cmd;

	bool m_hooksActive = false;
	std::atomic<bool> m_enabledAtomic{ false };
	std::atomic<bool> m_forceDump{ false };
	std::atomic<bool> m_printConsoleOnce{ false };
	std::string m_dumpOverridePath;
	std::mutex m_dumpPathMutex;

	std::thread::id m_mainThreadId{};
	std::chrono::steady_clock::time_point m_lastTickBegin{};
	std::chrono::steady_clock::time_point m_curTickBegin{};
	std::chrono::steady_clock::time_point m_lastReportTime{};
	bool m_hasLastTick = false;

	std::deque<int64_t> m_frameDeltaSamplesUs;
	int64_t m_frameDeltaSumUs = 0;
	std::deque<int64_t> m_scriptTickSamplesUs;
	int64_t m_scriptTickSumUs = 0;

	std::list<AutoDisconnect> m_globalHooks;
	std::unordered_map<fx::Resource*, std::list<AutoDisconnect>> m_resHooks;
	std::unordered_map<fx::Resource*, std::shared_ptr<bool>> m_resDefusers;
	std::unordered_map<fx::Resource*, RollingMetric> m_metrics;
	std::unordered_map<fx::Resource*, PendingTime> m_pending;
	std::mutex m_pendingMutex;

	std::string m_lastReportText;
	std::mutex m_reportMutex;

	std::atomic<bool> m_stopWriter{ false };
	std::mutex m_writerMutex;
	std::condition_variable m_writerCv;
	std::string m_pendingWriteText;
	std::string m_pendingWritePath;
	bool m_hasPendingWrite = false;
	std::thread m_writerThread;
};
}

DECLARE_INSTANCE_TYPE(fx::ServerResourceMonitor);
