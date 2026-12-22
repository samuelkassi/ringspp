#pragma once

#include "record/GhostFile.h"
#include <algorithm>
#include <cmath>

namespace rings
{
	inline bool GhostJump(const GhostFrame& a, const GhostFrame& b)
	{
		if (b.flags & GhostFlag::CarReplaced) return true;
		double distance2 = 0;
		for (int axis = 0; axis < 3; ++axis)
		{
			const double d = b.location[axis] - a.location[axis];
			distance2 += d * d;
		}
		// Allow some jitter beyond the maximum car speed, even for short resets.
		const double limit = std::clamp(3000 * (b.time - a.time) + 30, 60., 1000.);
		return distance2 > limit * limit;
	}

	// Index once per selection. The event counts frames already written, including
	// the teleport tick on Speed Rings. Kismet can report it a few ticks later.
	inline std::vector<size_t> GhostDeathFrames(const GhostRun& run)
	{
		const auto& frames = run.frames;
		std::vector<size_t> deaths;
		size_t previousCount = 0;
		bool terminalJump = false;
		for (const auto& event : run.events)
		{
			if (!event.is_object()) continue;
			const auto kind = event.find("kind");
			if (kind == event.end()) continue;
			if (*kind == "death_cancelled")
			{
				if (!deaths.empty()) deaths.pop_back();
				terminalJump = false;
				continue;
			}
			if (*kind != "death") continue;
			const auto count = event.find("frame");
			if (count == event.end() || !count->is_number_integer()) continue;
			const auto n = count->get<size_t>();
			if (!n || n > frames.size()) continue;
			size_t at = n - 1;
			// A jump already observed by an earlier death belongs to that attempt.
			for (size_t i = at; i > 0 && i >= previousCount && at - i < 12; --i)
			{
				if (GhostJump(frames[i - 1], frames[i]))
				{
					at = i - 1;
					break;
				}
			}
			deaths.push_back(at);
			previousCount = n;
			terminalJump = n == frames.size() && at + 2 == n;
		}
		// Older Speed Rings completions recorded the return to spawn without a
		// cancellation. Require a final-tick jump and exactly one excess event.
		if (terminalJump && run.header.contains("map") && run.header["map"] == "Speed Rings 3" &&
			run.header.contains("result"))
		{
			const auto& result = run.header["result"];
			if (result.contains("completed") && result["completed"] == true &&
				result.contains("deaths") && result["deaths"] == deaths.size() - 1)
				deaths.pop_back();
		}
		std::sort(deaths.begin(), deaths.end());
		return deaths;
	}

	// Keep the part of a screen segment inside 0..width by 0..height
	// (Liang-Barsky). Returns false when no part of it is on screen.
	inline bool ClipSegment(float& x0, float& y0, float& x1, float& y1, float width, float height)
	{
		const float dx = x1 - x0, dy = y1 - y0;
		const float p[4] = { -dx, dx, -dy, dy };
		const float q[4] = { x0, width - x0, y0, height - y0 };
		float t0 = 0, t1 = 1;
		for (int i = 0; i < 4; ++i)
		{
			if (p[i] == 0)
			{
				if (q[i] < 0) return false;
				continue;
			}
			const float r = q[i] / p[i];
			if (p[i] < 0)
			{
				if (r > t1) return false;
				t0 = std::max(t0, r);
			}
			else
			{
				if (r < t0) return false;
				t1 = std::min(t1, r);
			}
		}
		const float sx = x0, sy = y0;
		x0 = sx + t0 * dx;
		y0 = sy + t0 * dy;
		x1 = sx + t1 * dx;
		y1 = sy + t1 * dy;
		return true;
	}

	// Emit at most about 30 points, checking every intervening tick for
	// discontinuities. Never join two attempts or look through a recorded pause.
	template<class Emit>
	void UpcomingPath(const GhostRun& run, const std::vector<size_t>& deaths, double time, Emit emit)
	{
		const auto& frames = run.frames;
		auto next = std::upper_bound(frames.begin(), frames.end(), time,
			[](double t, const GhostFrame& f) { return t < f.time; });
		if (next == frames.end()) return;
		const size_t first = next == frames.begin() ? 0 : size_t(next - frames.begin() - 1);
		const auto death = std::lower_bound(deaths.begin(), deaths.end(), first);
		const auto last = death == deaths.end() ? frames.size() - 1 : *death;
		double sample = time + 0.05;
		size_t drawn = first;
		size_t i = first;
		while (i < last && i - first < 360)
		{
			const auto& a = frames[i];
			const auto& b = frames[i + 1];
			if (b.time > time + 1.5 || b.pauseBefore > 0 || b.time - a.time > 0.1 ||
				GhostJump(a, b)) break;
			++i;
			if (b.time >= sample)
			{
				emit(b);
				drawn = i;
				sample = b.time + 0.05;
			}
		}
		if (i != drawn) emit(frames[i]);
	}
}
