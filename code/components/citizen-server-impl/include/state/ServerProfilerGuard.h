#pragma once

#include <ServerInstanceBase.h>
#include <console/Console.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace fx
{
class ServerProfilerGuard : public fwRefCountable, public fx::IAttached<fx::ServerInstanceBase>
{
public:
	ServerProfilerGuard() = default;
	virtual ~ServerProfilerGuard();

	virtual void AttachToObject(fx::ServerInstanceBase* instance) override;

private:
	void HandleProfilerCommand(const ProgramArguments& args);
	void ForwardProfilerCommand(const ProgramArguments& args) const;
	void WatchdogLoop();

	bool CheckMemoryForRecording(std::string& outReason) const;
	bool CheckMemoryForExport(size_t eventCount, bool isJsonOrView, std::string& outReason) const;
	bool CheckMemoryForViewFile(uint64_t fileBytes, std::string& outReason) const;

private:
	fx::ServerInstanceBase* m_instance = nullptr;

	std::shared_ptr<ConVar<bool>> m_enabledVar;
	std::shared_ptr<ConVar<int>> m_maxSecondsVar;
	std::shared_ptr<ConVar<int>> m_maxFramesVar;
	std::shared_ptr<ConVar<int>> m_maxEventsVar;
	std::shared_ptr<ConVar<int>> m_stopRamPctVar;
	std::shared_ptr<ConVar<int>> m_saveMaxRamPctVar;
	std::shared_ptr<ConVar<int>> m_jsonMaxEventsVar;
	std::shared_ptr<ConVar<int>> m_viewMaxFileMbVar;
	std::shared_ptr<ConVar<bool>> m_allowUnboundedVar;

	std::shared_ptr<ConsoleCommand> m_profilerCmd;

	std::atomic<uint64_t> m_sessionGen{ 0 };
	std::atomic<bool> m_stopThread{ false };
	std::mutex m_cvMutex;
	std::condition_variable m_cv;
	std::thread m_watchdogThread;
};
}

DECLARE_INSTANCE_TYPE(fx::ServerProfilerGuard);
