#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace rings
{
	// Provisional Speed Rings 3 calibration from capture 01-51-17 and run 015135.
	inline constexpr float kSpeedRingsStartY = -11050.f;

	inline std::optional<float> StartCrossing(float previousY, float y, float gate)
	{
		if (previousY > gate && y <= gate)
			return (previousY - gate) / (previousY - y);
		return std::nullopt;
	}

	// What the plugin knows about one map, read from map_profiles.json.
	struct MapProfile
	{
		std::string name;                  // written to the CSV files
		std::vector<std::string> match;    // map labels (state file name or engine map name), any case
		// Kismet counts that identify the map however it was loaded (0: none).
		// "fingerprint": { "variables": 154, "objects": 1481 }
		int fingerprintVariables = 0;
		int fingerprintObjects = 0;
		int finalLevel = 0;                // 0: unknown, the run is only completed by the finish signal

		std::string levelVar = "Level";    // int, +1 per level cleared

		// Run start: "timing_var" (a bool goes 0 to 1) or "takeoff" (the car's first
		// takeoff after map load, or after a respawn on level 1).
		std::string start = "timing_var";
		std::string timingVar;             // bool, 1 while the map timer runs
		// Takeoff maps: only a takeoff within this radius of this point starts the run
		// (the ramp where the map timer starts). No point: any takeoff on level 1.
		bool hasStartPoint = false;
		float startPoint[3] = { 0.f, 0.f, 0.f };
		float startRadius = 2000.f;
		std::optional<float> startGateY; // negative Y crossing replaces takeoff inside the ramp area

		// Deaths: "kismet" (the map's own counter) or "teleport" (the car moves further
		// in one physics tick than is possible).
		std::string deaths = "kismet";
		std::string deathsVar;             // int
		float teleportMinDistance = 1500.f; // units in one physics tick

		// Time source written to the CSV files: "map" (world time from the map timer's
		// start, checked against its Minutes:Seconds) or "plugin" (the plugin's own
		// clock on world time, which also pauses with the game).
		std::string clock = "map";
		std::string timerSecondsVar;       // int, optional
		std::string timerMinutesVar;       // int, optional

		// Variables (any type) whose change means the run was finished.
		std::vector<std::string> finishVars;
		// Mode label and the bool that is 1 in that mode, checked in order. None: "Default".
		std::vector<std::pair<std::string, std::string>> modeVars;

		// Optional limits ("thresholds" in the JSON). A run that breaks one is flagged
		// excluded in runs.csv with the reason; nothing is deleted.
		std::optional<int> maxDeaths;
		std::optional<double> maxTimeS;    // JSON: seconds, or "m:ss" / "m:ss.mmm"
		std::optional<int> minLevel;       // levels reached
	};

	// Loads the profiles. Writes the built-in file if there is none, and replaces
	// a file from an older plugin version after backing it up. On an error the
	// built-in profiles are used and `message` says why.
	std::vector<MapProfile> LoadMapProfiles(const std::filesystem::path& path, std::string& message, bool* trusted = nullptr);

	// Writes one map's thresholds into the file (an empty optional removes that
	// limit), after copying the file to a unique map_profiles.json.bak-* file. False with `message`
	// on an error; the file is then unchanged.
	bool SaveThresholds(const std::filesystem::path& path, const std::string& mapName, std::optional<int> maxDeaths,
		std::optional<double> maxTimeS, std::optional<int> minLevel, std::string& message);
}
