#include <utility>
#include "CTimerManager.h"
#include "CTimerTask.h"
#include "../thread/CThreadPool.h"
#include "../log/CLogger.h"
#include <condition_variable>
#include <unordered_map>
#include <queue>
#include <stdexcept>

CThreadPool* GetThreadPool();

namespace timer
{
	using namespace std::chrono;
	using _TyClock = steady_clock;
	using _TyTask = std::shared_ptr<CTimerTask>;

	struct CTimerManager::CState final : std::enable_shared_from_this<CState>
	{
		template <class _TyPoint>
		using _TyHeap = std::priority_queue<std::pair<_TyPoint, _TyId>, std::vector<std::pair<_TyPoint, _TyId>>, std::greater<>>;
		std::mutex m_mutex;
		std::condition_variable m_wake;
		std::unordered_map<_TyId, _TyTask> m_tasks;
		_TyHeap<_TyClock::time_point> m_relative;
		_TyHeap<_TyTime> m_calendar;
		_TyId m_next{};
		bool m_stopping{ false };
		std::thread m_worker;

		static bool Calendar(const CConfig& cfg)
		{
			return Type::Daily == cfg.m_type || Type::Weekly == cfg.m_type || Type::At == cfg.m_type;
		}

		static bool CatchUp(CTimerTask& task, _TyTime now)
		{
			CConfig& cfg = task.m_config;
			_TyTime& planned = task.m_planned;
			if (now <= planned)
			{
				return true;
			}
			if (Type::At != cfg.m_type)
			{
				planned += cfg.m_period * ((now - planned) / cfg.m_period);
			}
			if (now == planned || Miss::Latest == cfg.m_miss || (Miss::Within == cfg.m_miss && now - planned <= cfg.m_grace))
			{
				return true;
			}
			if (Type::At == cfg.m_type)
			{
				return false;
			}
			planned += cfg.m_period;
			return true;
		}

		void Schedule(const CTimerTask& task)
		{
			if (Calendar(task.m_config))
			{
				m_calendar.emplace(task.m_planned, task.m_id);
			}
			else
			{
				m_relative.emplace(task.m_due, task.m_id);
			}
			m_wake.notify_all();
		}

		void Finish(const _TyTask& task)
		{
			std::lock_guard lock(m_mutex);
			task->m_runner = {};

			m_wake.notify_all();
			CConfig& cfg = task->m_config;
			if (task->m_cancelled || m_stopping || Type::Once == cfg.m_type || Type::At == cfg.m_type)
			{
				m_tasks.erase(task->m_id);
				return;
			}
			if (Calendar(cfg))
			{
				task->m_planned += cfg.m_period;
				CatchUp(*task, system_clock::now());
			}
			else
			{
				_TyClock::time_point now = _TyClock::now();
				if (Type::FixedDelay == cfg.m_type)
				{
					task->m_due = now + cfg.m_period;
				}
				else
				{
					task->m_due += cfg.m_period * (1 + (now - task->m_due) / cfg.m_period);
				}
			}
			Schedule(*task);
		}

		void Execute(const _TyTask& task)
		{
			{
				std::lock_guard lock(m_mutex);
				if (m_stopping || task->m_cancelled)
				{
					return;
				}
				task->m_runner = std::this_thread::get_id();
			}
			try
			{
				if (_TyClock::now() - task->m_due > seconds(1))
				{
					CLogger::Write(Level::Warning, "timer", "Late callback: ", task->m_config.m_name);
				}
				task->m_callback(task->m_stop.get_token(), task->m_planned);
			}
			catch (const std::exception& error)
			{
				CLogger::Write(Level::Error, "timer", task->m_config.m_name, ": ", error.what());
			}
			catch (...)
			{
				CLogger::Write(Level::Error, "timer", "Callback failed: ", task->m_config.m_name);
			}
			Finish(task);
		}

		void Dispatch(const _TyTask& task)
		{
			bool accepted = false;
			try
			{
				std::function<void()> run = [self = shared_from_this(), task]()
				{
					self->Execute(task);
				};
				const _TyPost& post = task->m_config.m_post;
				accepted = post ? post(std::move(run)) : GetThreadPool()->TryPushTask(std::move(run));
			}
			catch (...)
			{
				accepted = false;
			}
			if (!accepted)
			{
				CLogger::Write(Level::Error, "timer", "Dispatch failed: ", task->m_config.m_name);
				Finish(task);
			}
		}

		template <class _TyPoint>
		_TyTask Head(_TyHeap<_TyPoint>& heap)
		{
			while (!heap.empty())
			{
				if (m_tasks.contains(heap.top().second))
				{
					return m_tasks.at(heap.top().second);
				}
				heap.pop();
			}
			return {};
		}

		void Run()
		{
			std::unique_lock lock(m_mutex);
			while (!m_stopping)
			{
				_TyTask relative = Head(m_relative);
				_TyTask calendar = Head(m_calendar);
				_TyClock::time_point now = _TyClock::now();
				_TyTime wall = system_clock::now();
				_TyTask task;
				if (nullptr != relative && relative->m_due <= now)
				{
					task = relative;
					m_relative.pop();
					task->m_planned = wall - duration_cast<system_clock::duration>(now - task->m_due);
				}
				else if (nullptr != calendar && calendar->m_planned <= wall)
				{
					task = calendar;
					m_calendar.pop();
					if (wall - task->m_planned > seconds(1))
					{
						if (!CatchUp(*task, wall))
						{
							m_tasks.erase(task->m_id);
							continue;
						}
						if (task->m_planned > wall)
						{
							Schedule(*task);
							continue;
						}
					}
					task->m_due = now;
				}
				else
				{
					_TyClock::time_point next = nullptr == relative ? _TyClock::time_point::max() : relative->m_due;
					if (nullptr != calendar)
					{
						next = std::min(next, now + std::min<system_clock::duration>(seconds(1), calendar->m_planned - wall));
					}
					if (_TyClock::time_point::max() == next)
					{
						m_wake.wait(lock);
					}
					else
					{
						m_wake.wait_until(lock, next);
					}
					continue;
				}
				task->m_posting = true;
				lock.unlock();
				Dispatch(task);
				lock.lock();
				{
					task->m_posting = false;
					if (task->m_cancelled && std::thread::id{} == task->m_runner)
					{
						m_tasks.erase(task->m_id);
					}
					m_wake.notify_all();
				}
			}
		}

		void Remove(_TyId id, bool wait)
		{
			std::unique_lock lock(m_mutex);
			const auto mIter = m_tasks.find(id);
			if (m_tasks.end() == mIter)
			{
				return;
			}
			_TyTask task = mIter->second;
			task->m_cancelled = true;
			if (!task->m_posting && std::thread::id{} == task->m_runner)
			{
				m_tasks.erase(mIter);
			}
			m_wake.notify_all();
			lock.unlock();
			task->m_stop.request_stop();
			lock.lock();
			while (wait && (task->m_posting || std::thread::id{} != task->m_runner) && std::this_thread::get_id() != task->m_runner)
			{
				if (std::cv_status::timeout == m_wake.wait_for(lock, seconds(5)))
				{
					CLogger::Write(Level::Warning, "timer", "Waiting for ", task->m_config.m_name);
				}
			}
			if (!task->m_posting && std::thread::id{} == task->m_runner)
			{
				m_tasks.erase(id);
			}
		}
	};

	CTimerManager& CTimerManager::Instance()
	{
		static CTimerManager manager;
		return manager;
	}

	CTimerManager::CTimerManager() : m_state(std::make_shared<CState>())
	{
		m_state->m_worker = std::thread([state = m_state]()
		{
			state->Run();
		});
	}

	CTimerManager::~CTimerManager()
	{
		Stop();
	}

	_TyId CTimerManager::Repeat(std::string name, _TyDelay period, _TyCallback&& callback, bool immediate)
	{
		return Register({ std::move(name), Type::FixedDelay, immediate ? _TyDelay::zero() : period, period }, std::move(callback));
	}

	_TyId CTimerManager::Register(CConfig cfg, _TyCallback&& callback)
	{
		if (!callback || cfg.m_delay < _TyDelay::zero() || ((Type::FixedDelay == cfg.m_type || Type::FixedRate == cfg.m_type) && cfg.m_period <= _TyDelay::zero()))
		{
			throw std::invalid_argument("Invalid timer");
		}
		_TyTask task = std::make_shared<CTimerTask>();
		if (Type::Daily == cfg.m_type)
		{
			cfg.m_period = hours(24);
		}
		if (Type::Weekly == cfg.m_type)
		{
			cfg.m_period = hours(168);
		}
		task->m_config = std::move(cfg);
		task->m_callback = std::move(callback);
		task->m_due = _TyClock::now() + task->m_config.m_delay;
		task->m_planned = task->m_config.m_anchor;
		if (CState::Calendar(task->m_config) && !CState::CatchUp(*task, system_clock::now()))
		{
			return 0;
		}
		std::lock_guard lock(m_state->m_mutex);
		if (m_state->m_stopping)
		{
			return 0;
		}
		task->m_id = ++m_state->m_next;
		m_state->m_tasks.emplace(task->m_id, task);
		m_state->Schedule(*task);
		return task->m_id;
	}

	void CTimerManager::Cancel(_TyId id)
	{
		m_state->Remove(id, false);
	}

	void CTimerManager::CancelAndWait(_TyId id)
	{
		m_state->Remove(id, true);
	}

	void CTimerManager::Stop()
	{
		std::vector<_TyTask> tasks;
		{
			std::lock_guard lock(m_state->m_mutex);
			if (m_state->m_stopping)
			{
				return;
			}
			m_state->m_stopping = true;
			for (const auto& item : m_state->m_tasks)
			{
				tasks.push_back(item.second);
			}
		}
		m_state->m_wake.notify_all();
		for (const auto& task : tasks)
		{
			task->m_stop.request_stop();
		}
		m_state->m_worker.join();
		for (const auto& task : tasks)
		{
			CancelAndWait(task->m_id);
		}
	}

	CTimerSignal::CTimerSignal(std::mutex& mutex, std::condition_variable& condition, _TyDelay delay, bool repeat)
	{
		CConfig cfg{ "event loop wake", repeat ? Type::FixedRate : Type::Once, delay, delay };
		cfg.m_post = [this, &mutex, &condition](std::function<void()>&& run)
		{
			std::lock_guard lock(mutex);
			m_due = std::move(run);
			condition.notify_one();
			return true;
		};
		m_id = CTimerManager::Instance().Register(std::move(cfg), [](std::stop_token, _TyTime)
		{
		});
	}

	CTimerSignal::~CTimerSignal()
	{
		CTimerManager::Instance().CancelAndWait(m_id);
	}

	bool CTimerSignal::Ready() const
	{
		return 0 == m_id || nullptr != m_due;
	}

	std::function<void()> CTimerSignal::Take()
	{
		return std::exchange(m_due, {});
	}
} // namespace timer
