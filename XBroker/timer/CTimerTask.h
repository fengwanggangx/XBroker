#pragma once
#include "TimerTypes.h"
#include <thread>

namespace timer
{
	struct CTimerTask
	{
		_TyId m_id{};
		CConfig m_config;
		_TyCallback m_callback;
		std::stop_source m_stop;
		std::thread::id m_runner;
		std::chrono::steady_clock::time_point m_due{};
		_TyTime m_planned{};
		bool m_posting{ false };
		bool m_cancelled{ false };
	};
} // namespace timer
