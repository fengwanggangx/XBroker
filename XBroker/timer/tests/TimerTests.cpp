#include "../CTimerManager.h"
#include "../BeijingTime.h"
#include "../../thread/CThreadPool.h"
#include "../../log/CLogger.h"
#include <cassert>
#include <latch>
#include <atomic>
using namespace std::chrono_literals;

CThreadPool* GetThreadPool()
{
	static CThreadPool pool(2);
	return &pool;
}

CLogger::~CLogger() = default;
CLogger* CLogger::Instance()
{
	static CLogger logger;
	return &logger;
}
void CLogger::WriteMessage(Level, const char*, const std::string&)
{
}

int main()
{
	timer::CTimerManager& manager = timer::CTimerManager::Instance();
	for (timer::Type type : { timer::Type::Once, timer::Type::At, timer::Type::Daily, timer::Type::Weekly })
	{
		std::promise<void> done;
		std::future<void> result = done.get_future();
		timer::CConfig cfg{ "test", type, 10ms };
		cfg.m_anchor = std::chrono::system_clock::now() + 30ms;
		if (timer::Type::Daily == type || timer::Type::Weekly == type)
		{
			cfg.m_anchor -= 24h * 7;
			cfg.m_miss = timer::Miss::Latest;
		}
		timer::_TyId id = manager.Register(cfg, [&done](std::stop_token, timer::_TyTime)
		{
			done.set_value();
		});
		assert(std::future_status::ready == result.wait_for(2s));
		manager.CancelAndWait(id);
	}
	// UTC+8 midnight is 16:00 UTC on the preceding date. No host timezone is consulted.
	using namespace std::chrono;
	timer::_TyTime now = system_clock::now();
	timer::_TyTime midnight = timer::BeijingTime(year_month_day(floor<days>(now + 8h)), 0ms);
	assert(timer::BeijingTime(2026y / January / 1, 0ms) == sys_days(2025y / December / 31) + 16h);
	for (timer::Type type : { timer::Type::Daily, timer::Type::Weekly })
	{
		timer::CConfig calendar{ "missed", type };
		calendar.m_anchor = midnight - days(14);
		calendar.m_miss = timer::Miss::Latest;
		std::promise<timer::_TyTime> planned;
		std::future<timer::_TyTime> result = planned.get_future();
		timer::_TyId calendarId = manager.Register(calendar, [&planned](std::stop_token, timer::_TyTime original)
		{
			planned.set_value(original);
		});
		assert(std::future_status::ready == result.wait_for(2s));
		assert(midnight == result.get());
		manager.CancelAndWait(calendarId);
	}
	timer::CConfig missed{ "past", timer::Type::At };
	missed.m_anchor = now - 1h;
	for (timer::Miss policy : { timer::Miss::Skip, timer::Miss::Within })
	{
		missed.m_miss = policy;
		missed.m_grace = 5min;
		timer::_TyId skipped = manager.Register(missed, [](std::stop_token, timer::_TyTime)
		{
			std::abort();
		});
		assert(0 == skipped);
	}
	missed.m_grace = 2h;
	std::promise<timer::_TyTime> recovered;
	std::future<timer::_TyTime> recovery = recovered.get_future();
	timer::_TyId delayed = manager.Register(missed, [&recovered](std::stop_token, timer::_TyTime original)
	{
		recovered.set_value(original);
	});
	assert(std::future_status::ready == recovery.wait_for(2s));
	assert(missed.m_anchor == recovery.get());
	manager.CancelAndWait(delayed);

	for (timer::Type type : { timer::Type::FixedRate, timer::Type::FixedDelay })
	{
		std::atomic_int runs{};
		std::atomic_bool active{};
		timer::_TyId id = manager.Register({ "slow", type, 0ms, 10ms }, [&](std::stop_token, timer::_TyTime)
		{
			bool concurrent = active.exchange(true);
			assert(!concurrent);
			++runs;
			std::this_thread::sleep_for(25ms);
			active = false;
		});
		std::this_thread::sleep_for(180ms);
		manager.CancelAndWait(id);
		assert(!active && 2 <= runs && 7 >= runs);
	}
	std::latch queued(1);
	std::function<void()> pending;
	timer::CConfig cfg{ "queued" };
	cfg.m_post = [&](std::function<void()>&& run)
	{
		pending = std::move(run);
		queued.count_down();
		return true;
	};
	timer::_TyId id = manager.Register(cfg, [](std::stop_token, timer::_TyTime)
	{
		std::abort();
	});
	queued.wait();
	manager.CancelAndWait(id);
	pending();
	std::atomic_int attempts{};
	cfg.m_type = timer::Type::FixedRate;
	cfg.m_period = 10ms;
	cfg.m_post = [&](std::function<void()>&&)
	{
		++attempts;
		return false;
	};
	id = manager.Register(cfg, [](std::stop_token, timer::_TyTime)
	{
		std::abort();
	});
	std::this_thread::sleep_for(100ms);
	manager.CancelAndWait(id);
	assert(1 < attempts);
	std::latch started(1);
	id = manager.Repeat("cancel", 10ms, [&](std::stop_token stop, timer::_TyTime)
	{
		started.count_down();
		while (!stop.stop_requested())
		{
			std::this_thread::yield();
		}
	}, true);
	started.wait();
	manager.Cancel(id);
	manager.CancelAndWait(id);
	std::mutex mutex;
	std::condition_variable ready;
	{
		timer::CTimerSignal signal(mutex, ready, 10ms, true);
		for (int i = 0; i < 5; ++i)
		{
			std::unique_lock lock(mutex);
			bool woke = ready.wait_for(lock, 2s, [&signal]()
			{
				return signal.Ready();
			});
			assert(woke);
			std::function<void()> run = signal.Take();
			lock.unlock();
			run();
		}
	}
	manager.Stop();
	GetThreadPool()->ShutDown();
	bool accepted = GetThreadPool()->TryPushTask([]()
	{
		std::abort();
	});
	assert(!accepted);
	return 0;
}
