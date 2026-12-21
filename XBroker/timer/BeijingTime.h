#pragma once
#include "TimerTypes.h"
#include <stdexcept>

namespace timer
{
	// Convert a Beijing calendar date and time of day to a daily, weekly or one-shot anchor.
	inline _TyTime BeijingTime(std::chrono::year_month_day date, _TyDelay timeOfDay)
	{
		using namespace std::chrono;
		if (!date.ok() || timeOfDay < _TyDelay::zero() || timeOfDay >= hours(24))
		{
			throw std::invalid_argument("Invalid Beijing calendar time");
		}
		return sys_days(date) + timeOfDay - hours(8);
	}
} // namespace timer
