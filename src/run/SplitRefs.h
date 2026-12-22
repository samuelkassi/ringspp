#pragma once

#include "third_party/nlohmann/json.hpp"
#include <string>
#include <vector>

namespace rings
{
	// What the overlay splits compare with (setting ringspp_split_compare).
	enum class SplitCompare
	{
		PbRun = 0, // both splits against the PB run
		Gold = 1,  // level split against gold splits, cumulative split against the PB run
		Ghost = 2, // both splits against the ghost being raced, PB run when no ghost is loaded
	};

	inline SplitCompare SplitCompareFrom(int value)
	{
		return value == 1 ? SplitCompare::Gold : value == 2 ? SplitCompare::Ghost : SplitCompare::PbRun;
	}

	// One run's times per level: index 0 is level 1, -1 where the level is missing.
	struct LevelTimes
	{
		std::string runId;
		std::vector<double> levelTimes;
		std::vector<double> cumulative;
		double total = 0.0;        // the run's total, or its last cumulative time when unfinished
		bool completed = false;
		double recordedDuration = -1.0;
		double Duration() const { return recordedDuration >= 0 ? recordedDuration : total; }

		// Times for one level, false when the run has none for it.
		bool Level(int level, double& out) const { return At(levelTimes, level, out); }
		bool Cumulative(int level, double& out) const { return At(cumulative, level, out); }

	private:
		static bool At(const std::vector<double>& values, int level, double& out)
		{
			if (level < 1 || static_cast<size_t>(level) > values.size() || values[level - 1] < 0.0)
				return false;
			out = values[level - 1];
			return true;
		}
	};

	// A ghost's level times from its run file's level table (rows with level,
	// level_time and cumulative_time). Rows with a bad level or negative or
	// missing times are skipped, so a partial or damaged table gives fewer levels
	// rather than wrong ones. Levels past the last row are missing.
	inline LevelTimes GhostLevelTimes(const std::string& runId, const nlohmann::json& levels, const nlohmann::json& result, double offset = 0.0)
	{
		LevelTimes out;
		out.runId = runId;
		if (levels.is_array())
			for (const auto& row : levels)
			{
				if (!row.is_object() || !row.contains("level") || !row["level"].is_number_integer())
					continue;
				const long long level = row["level"].get<long long>();
				if (level < 1 || level > 1000)
					continue;
				const auto time = [&](const char* key)
				{
					const auto it = row.find(key);
					return it != row.end() && it->is_number() && it->get<double>() >= 0.0 ? it->get<double>() : -1.0;
				};
				const size_t i = static_cast<size_t>(level - 1);
				if (out.levelTimes.size() <= i)
				{
					out.levelTimes.resize(i + 1, -1.0);
					out.cumulative.resize(i + 1, -1.0);
				}
				const auto shifted = [](double t, double adjustment) { return t >= adjustment ? t - adjustment : -1.; };
				out.levelTimes[i] = shifted(time("level_time"), i == 0 ? offset : 0.);
				out.cumulative[i] = shifted(time("cumulative_time"), offset);
			}
		for (auto it = out.cumulative.rbegin(); it != out.cumulative.rend(); ++it)
			if (*it >= 0.0)
			{
				out.total = *it;
				break;
			}
		if (result.is_object())
		{
			const auto completed = result.find("completed");
			out.completed = completed != result.end() && completed->is_boolean() && completed->get<bool>();
			const auto total = result.find("total_time");
			if (total != result.end() && total->is_number() && total->get<double>() >= 0.0)
			{
				out.recordedDuration = total->get<double>();
				if (out.completed && out.recordedDuration > offset)
					out.total = out.recordedDuration - offset;
			}
		}
		return out;
	}

	// The reference each split uses for one level. ghost is null when no ghost is
	// being raced: the ghost setting then falls back to the PB run (ghostFallback).
	struct SplitChoice
	{
		bool hasLevel = false;
		double level = 0.0;
		bool hasTotal = false;
		double total = 0.0;
		bool levelVsGold = false;
		bool vsGhost = false;
		bool ghostFallback = false;
	};

	inline SplitChoice ChooseSplits(SplitCompare mode, int level, const LevelTimes* pb,
		const std::vector<double>* gold, const LevelTimes* ghost)
	{
		SplitChoice c;
		if (mode == SplitCompare::Ghost && ghost)
		{
			c.vsGhost = true;
			c.hasLevel = ghost->Level(level, c.level);
			c.hasTotal = ghost->Cumulative(level, c.total);
			return c;
		}
		c.ghostFallback = mode == SplitCompare::Ghost;
		c.levelVsGold = mode == SplitCompare::Gold;
		if (c.levelVsGold)
		{
			if (gold && level >= 1 && static_cast<size_t>(level) <= gold->size() && (*gold)[level - 1] >= 0.0)
			{
				c.hasLevel = true;
				c.level = (*gold)[level - 1];
			}
		}
		else if (pb)
			c.hasLevel = pb->Level(level, c.level);
		if (pb)
			c.hasTotal = pb->Cumulative(level, c.total);
		return c;
	}
}
