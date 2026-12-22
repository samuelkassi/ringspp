#pragma once
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <string_view>

namespace rings::performance
{
	struct Sample { unsigned count = 0; double total = 0, peak = 0; };
	using Report = std::map<std::string_view, Sample>;
	inline Report samples;
	inline std::mutex gate;
	inline std::atomic<unsigned> session{ 0 }; // Odd while collecting.

	inline bool Toggle(Report& result)
	{
		std::lock_guard lock(gate);
		const bool start = !(session.fetch_add(1) & 1);
		result.swap(samples);
		samples.clear();
		return start;
	}

	// Labels are string literals. Avoid clock reads, allocation and locks when off.
	class Phase
	{
		using Clock = std::chrono::steady_clock;
		const unsigned id = session.load(std::memory_order_relaxed);
		const char* label;
		Clock::time_point start;
	public:
		explicit Phase(const char* name) : label(name)
		{
			if (id & 1) start = Clock::now();
		}
		~Phase() { Next(nullptr); }
		void Next(const char* name)
		{
			if (!(id & 1)) return;
			const auto end = Clock::now();
			if (label)
			{
				const double ms = std::chrono::duration<double, std::milli>(end - start).count();
				std::lock_guard lock(gate);
				if (id != session.load()) return;
				auto& s = samples[label];
				++s.count;
				s.total += ms;
				if (ms > s.peak) s.peak = ms;
			}
			label = name;
			start = end;
		}
	};
}
