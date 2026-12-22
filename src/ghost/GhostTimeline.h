#pragma once

#include "record/GhostFile.h"
#include <algorithm>
#include <cmath>
#include <format>
#include <optional>

namespace rings
{
	inline float GhostAlpha(float percent)
	{
		return 0.05f + 0.45f * std::clamp(percent, 0.f, 100.f) / 100.f;
	}

	inline std::string GhostTime(double seconds)
	{
		const auto ms = std::llround(std::max(0.0, seconds) * 1000);
		return std::format("{}:{:02}.{:03}", ms / 60000, ms / 1000 % 60, ms % 1000);
	}

	// Project the player onto the recorded path in their current level.
	// Positive means behind. Never interpolate across a respawn or a pause.
	// Where attempts overlap, favour the pass nearest in time.
	inline std::optional<double> PathGap(const GhostRun& run, int level, double time,
		float x, float y, float z)
	{
		size_t begin = 0, end = run.frames.size();
		bool found = false;
		int cleared = 0;
		for (const auto& row : run.levels)
		{
			if (row.value("level", 0) == level)
			{
				begin = row.value("start_frame", size_t{});
				end = row.value("end_frame", size_t{});
				found = true;
				break;
			}
			cleared = row.value("level", 0);
			begin = row.value("end_frame", size_t{});
		}
		if ((!found && level != cleared + 1) || end > run.frames.size() || begin >= end)
			return {};
		const double point[] = { x, y, z };
		double best = 1500.0 * 1500.0;
		std::optional<double> gap;
		for (size_t i = begin; i < end; ++i)
		{
			const auto& a = run.frames[i];
			const auto& b = run.frames[i + 1 < end ? i + 1 : i];
			double length = 0, dot = 0, distance = 0;
			for (int axis = 0; axis < 3; ++axis)
			{
				const double d = b.location[axis] - a.location[axis];
				const double p = point[axis] - a.location[axis];
				length += d * d;
				dot += d * p;
				distance += p * p;
			}
			const double span = b.time - a.time - b.pauseBefore;
			const double k = length > 0 && length < 1000000 && span > 0 && span < 0.1 &&
				!(b.flags & GhostFlag::CarReplaced) ? std::clamp(dot / length, 0.0, 1.0) : 0.0;
			distance += k * (k * length - 2 * dot);
			const double at = b.pauseBefore > 0 && time >= a.time && time <= a.time + b.pauseBefore && distance < 100.0
				? time : a.time + (k > 0 ? b.pauseBefore + k * span : 0);
			if (distance < best || (gap && std::abs(distance - best) < 0.01 && std::abs(time - at) < std::abs(*gap)))
			{
				best = distance;
				gap = time - at;
			}
		}
		return gap;
	}
}
