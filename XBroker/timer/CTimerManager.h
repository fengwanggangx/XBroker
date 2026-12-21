#pragma once
#include "TimerTypes.h"
#include <memory>
#include <condition_variable>
#include <mutex>

namespace timer
{
	class CTimerManager final
	{
	public:
		static CTimerManager& Instance();
		void Stop();
		_TyId Repeat(std::string name, _TyDelay period, _TyCallback&& callback, bool immediate = false);
		void Cancel(_TyId id);
		void CancelAndWait(_TyId id);
		_TyId Register(CConfig cfg, _TyCallback&& callback);

	private:
		CTimerManager();
		~CTimerManager();
		struct CState;
		std::shared_ptr<CState> m_state;
	};

	// Wake an existing serialized event loop without running business code on the scheduler.
	class CTimerSignal final
	{
	public:
		CTimerSignal(std::mutex& mutex, std::condition_variable& condition, _TyDelay delay, bool repeat);
		~CTimerSignal();
		CTimerSignal(const CTimerSignal& arg) = delete;
		CTimerSignal& operator=(const CTimerSignal& arg) = delete;
		bool Ready() const;
		std::function<void()> Take();

	private:
		_TyId m_id{};
		std::function<void()> m_due;
	};
} // namespace timer
