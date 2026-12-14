#include "log/CLogger.h"
#include "system/CBootLoader.h"
#include "network/CTcpServer.h"
#include <thread>
#ifdef __linux__
#include <cerrno>
#include <pthread.h>
#include <signal.h>
#endif
#include <iostream>

int main()
{
#ifdef __linux__
	// Workers inherit the mask. Never call libevent or the logger from a signal handler.
	sigset_t shutdownSignals;
	sigemptyset(&shutdownSignals);
	sigaddset(&shutdownSignals, SIGTERM);
	sigaddset(&shutdownSignals, SIGINT);
	if (pthread_sigmask(SIG_BLOCK, &shutdownSignals, nullptr) != 0)
	{
		std::cerr << "Cannot block shutdown signals\n";
		return 19;
	}
#endif
	CLogger::Initialize("xbroker");
	CLogger::Write(Level::Info, "startup", "Service starting");
	CBootLoader boot;
	if (!boot.Initialize())
	{
		CLogger::Write(Level::Error, "startup", boot.GetLastError());
		return boot.GetErrorCode();
	}

#ifdef __linux__
	std::jthread shutdown([&](std::stop_token stop)
	{
		const timespec timeout{ 0, 200000000 };
		while (!stop.stop_requested())
		{
			const int received = sigtimedwait(&shutdownSignals, nullptr, &timeout);
			if (received < 0 && (errno == EAGAIN || errno == EINTR))
				continue;
			if (received < 0)
				CLogger::Write(Level::Error, "shutdown", "Signal wait failed");
			else
				CLogger::Write(Level::Info, "shutdown", "Shutdown requested by signal ", received);
			// Finalize drains callbacks and releases the simulated ledger lease.
			boot.GetTcpServer().ShutDown();
			return;
		}
	});
#endif
	const bool success = boot.Run();
#ifdef __linux__
	shutdown.request_stop();
	shutdown.join();
#endif
	if (!success)
	{
		CLogger::Write(Level::Error, "startup", boot.GetLastError());
		return boot.GetErrorCode();
	}
	boot.Finalize();
	CLogger::Write(Level::Info, "startup", "Service stopped");
	return 0;
}
