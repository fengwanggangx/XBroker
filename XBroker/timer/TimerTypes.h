#pragma once
#include <chrono>
#include <functional>
#include <stop_token>
#include <string>
#include <cstdint>

namespace timer
{
	using _TyId = std::uint64_t;
	using _TyDelay = std::chrono::milliseconds;
	using _TyTime = std::chrono::system_clock::time_point;
	using _TyCallback = std::function<void(std::stop_token, _TyTime)>;
	using _TyPost = std::function<bool(std::function<void()>&&)>;

	enum class Type
	{
		Once,
		FixedRate,
		FixedDelay,
		Daily,
		Weekly,
		At
	};
	enum class Miss
	{
		Skip,
		Latest,
		Within
	};

	struct CConfig
	{
		std::string m_name;
		Type m_type{ Type::Once };
		_TyDelay m_delay{};
		_TyDelay m_period{};
		// Calendar anchor is an instant. Daily/weekly repeat at its Beijing time and weekday.
		_TyTime m_anchor{};
		Miss m_miss{ Miss::Skip };
		_TyDelay m_grace{};
		_TyPost m_post{};
	};
} // namespace timer
