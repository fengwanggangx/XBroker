#include "timer/CTimerManager.h"
#include "system/CShutdownSignal.h"
#include "log/CLogger.h"
#include "system/CBootLoader.h"
#include <iostream>

int main()
{
	if (!CShutdownSignal::Initialize())
	{
		std::cerr << "Cannot block shutdown signals\n";
		return 19;
	}
	CLogger::Initialize("xbroker");
	CLogger::Write(Level::Info, "startup", "Service starting");
	CBootLoader boot;
	if (!boot.Initialize() || !boot.Run())
	{
		CLogger::Write(Level::Error, "startup", boot.GetLastError());
		return boot.GetErrorCode();
	}
	boot.Finalize();
	timer::CTimerManager::Instance().Stop();
	CLogger::Write(Level::Info, "startup", "Service stopped");
	return 0;
}
