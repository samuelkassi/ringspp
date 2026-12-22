#pragma once

namespace rings
{
	struct Transition
	{
		int deaths;
		bool clear = false;
		bool complete = false;
		const char* end = nullptr;
	};

	// A checkpoint reset keeps the attempt alive only while the map
	// retains its progress. Never infer a finish from a manual regression.
	constexpr bool AtCheckpoint(int previous, int level, bool timerActive)
	{
		return previous >= 1 && level > 1 && level >= previous && level - previous <= 1 && timerActive;
	}

	// Attribute new deaths to the level in progress before applying any clear.
	inline Transition DecideTransition(int previous, int level, int finalLevel, bool stopped,
		bool finish, int counted, int observed)
	{
		Transition t{ counted };
		if (observed > counted)
		{
			// Bound marker work on corrupt input. Never award a PB on this path.
			if (observed - counted > 256)
				return { counted, false, false, "death counter jump" };
			t.deaths = observed;
		}
		if (level > previous && level - previous > 1)
			return { t.deaths, false, false, "missed level transitions" };
		if (finish || (previous == finalLevel && finalLevel > 0 && (level != previous || stopped)))
			return { t.deaths, true, true, "completed" };
		t.clear = level > previous;
		if (stopped) t.end = "timer stopped";
		else if (level < previous) t.end = "level went back";
		else if (observed < counted) t.end = "death counter reset";
		return t;
	}

	struct TimerReading
	{
		int minutes = -1, seconds = -1, lastValid = -1;
		double sampled = 0, validAt = 0;
		const char* state = "unavailable";
		bool valid = false;

		void Sample(int m, int s, double now, double elapsed)
		{
			minutes = m;
			seconds = s;
			sampled = now;
			valid = false;
			if (m < 0 || m > 35791393 || s < 0 || s >= 60)
				state = "invalid";
			else if (m * 60 + s < lastValid || (m == 0 && s == 0 && elapsed > 1.5))
				state = "reset";
			else
			{
				state = "valid";
				lastValid = m * 60 + s;
				validAt = now;
				valid = true;
			}
		}
	};
}
