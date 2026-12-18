#pragma once

#include <ScriptEngine.h>

#include <ClientRegistry.h>
#include <ResourceManager.h>
#include <ServerInstanceBaseRef.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>

#ifdef _WIN32
#include <Windows.h>
#else
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace fx
{
/// Safely parses a player server netID from raw script argument slot 0.
/// Accepts positive integer netIDs (1..65535) or readable decimal ASCII string pointers,
/// returning 0 without dereferencing invalid addresses (e.g. -1, handles >= 0x10000, floats, or poison values).
inline uint32_t SafeParseClientNetId(uintptr_t rawId, bool allowTempNetId = false)
{
	if (rawId == 0 || static_cast<intptr_t>(rawId) <= 0)
	{
		return 0;
	}

	// ScriptInvoker marks non-pointer integers on untyped/unsafe natives with 0xDEADBEEF in upper 32 bits
	if ((rawId >> 32) == 0xDEADBEEFULL)
	{
		return 0;
	}

	if (rawId < 0x10000)
	{
		return static_cast<uint32_t>(rawId);
	}

	// Reject non-canonical x64 addresses outside lower user-space half
	if (rawId > 0x00007FFFFFFFFFFFULL)
	{
		return 0;
	}

	char buf[16]{};
	size_t copied = 0;

#ifdef _WIN32
	while (copied < sizeof(buf) - 1)
	{
		uintptr_t addr = rawId + copied;
		MEMORY_BASIC_INFORMATION mbi{};
		if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == 0)
		{
			break;
		}

		const DWORD prot = mbi.Protect;
		const bool readable = (mbi.State == MEM_COMMIT)
			&& !(prot & (PAGE_NOACCESS | PAGE_GUARD))
			&& (prot & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
		if (!readable)
		{
			break;
		}

		uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
		size_t avail = (regionEnd > addr) ? static_cast<size_t>(regionEnd - addr) : 0;
		if (avail == 0)
		{
			break;
		}

		size_t toRead = (std::min)((sizeof(buf) - 1) - copied, avail);
		const char* p = reinterpret_cast<const char*>(addr);
		bool foundNul = false;
		for (size_t i = 0; i < toRead; ++i)
		{
			char c = p[i];
			if (c == '\0')
			{
				foundNul = true;
				break;
			}
			buf[copied++] = c;
		}
		if (foundNul)
		{
			break;
		}
	}
#else
	const pid_t selfPid = getpid();
	while (copied < sizeof(buf) - 1)
	{
		uintptr_t addr = rawId + copied;
		size_t pageAvail = 4096 - (addr & 0xFFF);
		size_t toRead = (std::min)((sizeof(buf) - 1) - copied, pageAvail);
		struct iovec localIov { buf + copied, toRead };
		struct iovec remoteIov { reinterpret_cast<void*>(addr), toRead };
		ssize_t n = process_vm_readv(selfPid, &localIov, 1, &remoteIov, 1, 0);
		if (n <= 0)
		{
			if (allowTempNetId && copied == 0 && rawId <= 0x00FFFFFFULL)
			{
				return static_cast<uint32_t>(rawId);
			}
			return 0;
		}

		bool foundNul = false;
		for (ssize_t i = 0; i < n; ++i)
		{
			if (buf[copied + static_cast<size_t>(i)] == '\0')
			{
				foundNul = true;
				copied += static_cast<size_t>(i);
				break;
			}
		}
		if (foundNul)
		{
			break;
		}
		copied += static_cast<size_t>(n);
	}
#endif

	buf[copied] = '\0';
	if (copied == 0 && allowTempNetId && rawId <= 0x00FFFFFFULL)
	{
		return static_cast<uint32_t>(rawId);
	}
	if (copied == 0 || static_cast<unsigned char>(buf[0]) < '0' || static_cast<unsigned char>(buf[0]) > '9')
	{
		return 0;
	}

	char* endPtr = nullptr;
	unsigned long parsed = std::strtoul(buf, &endPtr, 10);
	const unsigned long maxId = allowTempNetId ? 0xFFFFFFFFUL : 0xFFFFUL;
	if (endPtr == buf || *endPtr != '\0' || parsed == 0 || parsed > maxId)
	{
		return 0;
	}

	return static_cast<uint32_t>(parsed);
}
}

template<typename TFn>
inline auto MakeClientFunction(TFn fn, uintptr_t defaultValue = 0)
{
	return [=](fx::ScriptContext & context)
	{
		if (context.GetArgumentCount() == 0)
		{
			context.SetResult(defaultValue);
			return;
		}

		// get the current resource manager
		auto resourceManager = fx::ResourceManager::GetCurrent();

		// get the owning server instance
		auto instance = resourceManager->GetComponent<fx::ServerInstanceBaseRef>()->Get();

		// get the server's client registry
		auto clientRegistry = instance->GetComponent<fx::ClientRegistry>();

		uint32_t netId = fx::SafeParseClientNetId(context.GetArgument<uintptr_t>(0));

		if (netId == 0)
		{
			context.SetResult(defaultValue);
			return;
		}

		auto client = clientRegistry->GetClientByNetID(netId);
		if (!client && netId < 2049)
		{
			client = clientRegistry->GetClientBySlotID(netId);
		}

		if (!client)
		{
			context.SetResult(defaultValue);
			return;
		}

		context.SetResult(fn(context, client));
	};
};
