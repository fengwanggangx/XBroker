#pragma once

#include "../log/CLogger.h"
#include <cerrno>
#include <functional>
#include <pthread.h>
#include <signal.h>
#include <thread>
#include <utility>

class CShutdownSignal
{
public:
	// Block before creating any workers so they inherit the process shutdown mask.
	static bool Initialize()
	{
		sigset_t signals = SignalSet();
		return 0 == pthread_sigmask(SIG_BLOCK, &signals, nullptr);
	}

	explicit CShutdownSignal(std::function<void()>&& callback)
		: m_listener([callback = std::move(callback)](std::stop_token stop)
	{
		sigset_t signals = SignalSet();
		timespec timeout{ 0, 200000000 };
		while (!stop.stop_requested())
		{
			int received = sigtimedwait(&signals, nullptr, &timeout);
			if (0 > received)
			{
				int error = errno;
				if (EAGAIN == error || EINTR == error)
				{
					continue;
				}
				CLogger::Write(Level::Error, "shutdown", "Signal wait failed, errno ", error);
			}
			else
			{
				CLogger::Write(Level::Info, "shutdown", "Shutdown requested by signal ", received);
			}
			callback();
			return;
		}
	})
	{
	}

private:
	static sigset_t SignalSet()
	{
		sigset_t signals;
		sigemptyset(&signals);
		sigaddset(&signals, SIGTERM);
		sigaddset(&signals, SIGINT);
		return signals;
	}

	std::jthread m_listener;
};
