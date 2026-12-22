#include "pch.h"
#include "run/MapProfiles.h"
#include "run/CsvStore.h"
#include "FileText.h"
#include <set>

#include "third_party/nlohmann/json.hpp"

#include <format>
#include <fstream>
#include <sstream>

namespace rings
{
	namespace
	{
		using json = nlohmann::json;

		// Raise this when the built-in profiles change, so an older file gets replaced
		// (after a backup). A file the user edited keeps its version and is left alone
		// until the next plugin version with new profiles.
		constexpr int kProfilesVersion = 4;

		// A map entry takes every
		// field of its base and then its own fields.
		constexpr const char* kDefaultProfiles = R"json({
  "profiles_version": 4,
  "bases": {
    "lethamyr": {
      "level_var": "Level",
      "start": "timing_var",
      "timing_var": "Timing",
      "deaths": "kismet",
      "deaths_var": "Deaths",
      "clock": "map",
      "timer_seconds_var": "Seconds",
      "timer_minutes_var": "Minutes",
      "final_level": 20,
      "mode_vars": [
        ["Impossible", "ImpossibleMode"],
        ["Hard", "HardMode"],
        ["Normal", "NormalMode"]
      ]
    }
  },
  "maps": [
    { "name": "Neon Heights Rings", "base": "lethamyr", "match": ["Neon Heights Rings"],
      "fingerprint": { "variables": 154, "objects": 1481 } },
    { "name": "Ice Rings", "base": "lethamyr", "match": ["Ice Rings"],
      "fingerprint": { "variables": 312, "objects": 2374 } },
    { "name": "Medieval Rings", "base": "lethamyr", "match": ["Medieval Rings"],
      "fingerprint": { "variables": 154, "objects": 1669 } },
    {
      "name": "Speed Rings 3",
      "match": ["rings 3", "Speed Rings 3"],
      "fingerprint": { "variables": 105, "objects": 548 },
      "final_level": 14,
      "level_var": "Level",
      "start": "takeoff",
      "start_point": [-6700, -11000, 860],
      "start_radius": 2000,
      "deaths": "teleport",
      "teleport_min_distance": 1500,
      "clock": "plugin"
    }
  ]
}
)json";

		// Seconds as a number, or text "m:ss" or "m:ss.mmm".
		double ParseTime(const json& value, const std::string& mapName)
		{
			if (value.is_number())
			{
				const auto seconds = value.get<double>();
				if (seconds > 0 && seconds <= 1000000000) return seconds;
			}
			if (value.is_string())
				if (auto seconds = csv::Clock(value.get_ref<const std::string&>())) return *seconds;
			throw std::runtime_error(mapName + ": max_time must be positive seconds or m:ss");
		}

		MapProfile FromJson(const json& j)
		{
			MapProfile p;
			p.name = j.value("name", std::string());
			if (j.contains("match"))
				for (const auto& m : j.at("match"))
					p.match.push_back(m.get<std::string>());
			if (p.match.empty() && !p.name.empty())
				p.match.push_back(p.name);
			p.finalLevel = j.value("final_level", 0);
			if (j.contains("fingerprint") && j.at("fingerprint").is_object())
			{
				p.fingerprintVariables = j.at("fingerprint").value("variables", 0);
				p.fingerprintObjects = j.at("fingerprint").value("objects", 0);
			}
			p.levelVar = j.value("level_var", p.levelVar);
			p.start = j.value("start", p.start);
			p.timingVar = j.value("timing_var", std::string());
			if (j.contains("start_point"))
			{
				const json& point = j.at("start_point");
				if (!point.is_array() || point.size() != 3)
					throw std::runtime_error(p.name + ": start_point must be [x, y, z]");
				for (size_t i = 0; i < 3; i++)
					p.startPoint[i] = point.at(i).get<float>();
				p.hasStartPoint = true;
			}
			p.startRadius = j.value("start_radius", p.startRadius);
			if (j.contains("start_gate_y"))
			{
				if (!j.at("start_gate_y").is_null())
					p.startGateY = j.at("start_gate_y").get<float>();
			}
			else if (p.name == "Speed Rings 3" && p.hasStartPoint)
				p.startGateY = kSpeedRingsStartY;
			p.deaths = j.value("deaths", p.deaths);
			p.deathsVar = j.value("deaths_var", std::string());
			p.teleportMinDistance = j.value("teleport_min_distance", p.teleportMinDistance);
			p.clock = j.value("clock", p.clock);
			p.timerSecondsVar = j.value("timer_seconds_var", std::string());
			p.timerMinutesVar = j.value("timer_minutes_var", std::string());
			if (j.contains("finish_vars"))
				for (const auto& v : j.at("finish_vars"))
					p.finishVars.push_back(v.get<std::string>());
			if (j.contains("mode_vars"))
				for (const auto& m : j.at("mode_vars"))
					p.modeVars.emplace_back(m.at(0).get<std::string>(), m.at(1).get<std::string>());
			if (j.contains("thresholds") && !j.at("thresholds").is_object())
				throw std::runtime_error(p.name + ": thresholds must be an object");
			if (j.contains("thresholds"))
			{
				const json& t = j.at("thresholds");
				for (const char* field : { "max_deaths", "min_level" })
					if (t.contains(field) && !t[field].is_null() && (!t[field].is_number_integer() ||
						t[field] < 0 || t[field] > (std::string_view(field) == "min_level" ? 1000 : INT_MAX)))
						throw std::runtime_error(p.name + ": invalid " + field);
				if (t.contains("max_deaths") && !t.at("max_deaths").is_null())
					p.maxDeaths = t.at("max_deaths").get<int>();
				if (t.contains("max_time") && !t.at("max_time").is_null())
					p.maxTimeS = ParseTime(t.at("max_time"), p.name);
				if (t.contains("min_level") && !t.at("min_level").is_null())
					p.minLevel = t.at("min_level").get<int>();
			}
			return p;
		}

		// Checks the fields that would make the tracker misbehave. Empty when fine.
		std::string Problem(const MapProfile& p)
		{
			if (p.name.empty())
				return "a map has no name";
			if (p.levelVar.empty())
				return p.name + ": level_var is empty";
			if (p.start != "timing_var" && p.start != "takeoff")
				return p.name + ": start must be timing_var or takeoff";
			if (p.start == "timing_var" && p.timingVar.empty())
				return p.name + ": start is timing_var but timing_var is empty";
			if (p.deaths != "kismet" && p.deaths != "teleport")
				return p.name + ": deaths must be kismet or teleport";
			if (p.deaths == "kismet" && p.deathsVar.empty())
				return p.name + ": deaths is kismet but deaths_var is empty";
			if (p.clock != "map" && p.clock != "plugin")
				return p.name + ": clock must be map or plugin";
			if (p.finalLevel < 0 || p.finalLevel > 1000 || (!p.finalLevel && p.finishVars.empty()))
				return p.name + ": set final_level (1 to 1000) or finish_vars";
			for (const auto& name : p.finishVars)
				if (name.find_first_not_of(" \t\r\n") == std::string::npos)
					return p.name + ": empty finish variable";
			return {};
		}

		std::vector<MapProfile> Parse(const std::string& text)
		{
			const json root = json::parse(text);
			std::vector<MapProfile> profiles;
			const json bases = root.value("bases", json::object());
			if (!bases.is_object() || !root.at("maps").is_array() || root.at("maps").empty())
				throw std::runtime_error("Expected a nonempty maps array and an optional bases object");
			if (!root.contains("profiles_version") || !root["profiles_version"].is_number_integer() ||
				root["profiles_version"] < 0 || root["profiles_version"] > kProfilesVersion)
				throw std::runtime_error("Missing or unsupported profiles_version");
			std::set<std::string> names;
			for (const json& entry : root.at("maps"))
			{
				if (!entry.is_object()) throw std::runtime_error("Expected a map object");
				json merged = json::object();
				if (entry.contains("base"))
				{
					const std::string base = entry.at("base").get<std::string>();
					if (!bases.contains(base))
						throw std::runtime_error(std::format("base \"{}\" not found", base));
					merged = bases.at(base);
				}
				merged.update(entry);
				MapProfile p = FromJson(merged);
				const std::string problem = Problem(p);
				if (!problem.empty())
					throw std::runtime_error(problem);
				if (!names.insert(p.name).second) throw std::runtime_error("Duplicate map: " + p.name);
				profiles.push_back(std::move(p));
			}
			return profiles;
		}

		// The built-in profiles plus what the user added to an older file: the
		// "thresholds" of built-in maps, and whole maps (and their bases) that are
		// not built in, such as a map added from a draft profile.
		std::string WithThresholdsFrom(const std::string& oldText)
		{
			json fresh = json::parse(kDefaultProfiles);
			{
				const json old = json::parse(oldText);
				bool any = false;
				for (const json& oldMap : old.value("maps", json::array()))
				{
					const std::string name = oldMap.value("name", std::string());
					bool builtIn = false;
					for (json& map : fresh.at("maps"))
						if (map.value("name", std::string()) == name)
						{
							builtIn = true;
							if (oldMap.contains("thresholds"))
							{
								map["thresholds"] = oldMap.at("thresholds");
								any = true;
							}
						}
					if (!builtIn && !name.empty())
					{
						fresh["maps"].push_back(oldMap);
						any = true;
					}
				}
				// items() borrows the JSON object for the lifetime of the loop.
				const auto bases = old.value("bases", json::object());
				for (const auto& [baseName, base] : bases.items())
					if (!fresh["bases"].contains(baseName))
					{
						fresh["bases"][baseName] = base;
						any = true;
					}
				if (!any)
					return kDefaultProfiles; // keep the built-in layout as written
			}
			return fresh.dump(2) + "\n";
		}

		std::string ReadProfiles(const std::filesystem::path& path)
		{
			std::ifstream in(path, std::ios::binary | std::ios::ate);
			const auto size = in.tellg();
			if (!in || size < 0) throw std::runtime_error("Cannot open map_profiles.json");
			if (size > 4 * 1024 * 1024) throw std::runtime_error("map_profiles.json exceeds 4 MiB");
			std::string text(static_cast<size_t>(size), '\0');
			in.seekg(0);
			if (!in.read(text.data(), size)) throw std::runtime_error("Incomplete profile read");
			return text;
		}

		void ReplaceProfiles(const std::filesystem::path& path, const std::string& before, const std::string& after)
		{
			Parse(after);
			if (after.size() > 4 * 1024 * 1024) throw std::runtime_error("Updated profiles exceed 4 MiB");
			auto backup = path;
			backup += csv::AttemptId(".bak-");
			csv::Publish(backup, before, false);
			if (ReadProfiles(backup) != before || ReadProfiles(path) != before)
				throw std::runtime_error("Profiles changed during save or backup verification failed");
			csv::Publish(path, after, true);
		}
	}

	bool SaveThresholds(const std::filesystem::path& path, const std::string& mapName, std::optional<int> maxDeaths,
		std::optional<double> maxTimeS, std::optional<int> minLevel, std::string& message)
	{
		try
		{
			const auto original = ReadProfiles(path);
			Parse(original);
			auto root = json::parse(original);
			if (root.value("profiles_version", 0) != kProfilesVersion)
				throw std::runtime_error("Restart Rocket League to upgrade the profile file before editing it");
			if (maxTimeS && (!std::isfinite(*maxTimeS) || *maxTimeS <= 0))
				throw std::runtime_error("Invalid time limit");
			for (auto& map : root.at("maps"))
			{
				if (map.value("name", "") != mapName) continue;
				auto limits = map.value("thresholds", json::object());
				auto set = [&](const char* field, auto value) {
					if (value) limits[field] = *value;
					else limits.erase(field);
				};
				set("max_deaths", maxDeaths);
				set("max_time", maxTimeS);
				set("min_level", minLevel);
				if (limits.empty() && !map.contains("base")) map.erase("thresholds");
				else map["thresholds"] = limits;
				ReplaceProfiles(path, original, root.dump(2) + "\n");
				message = "Saved thresholds for " + mapName;
				return true;
			}
			message = "Map not found in map_profiles.json: " + mapName;
		}
		catch (const std::exception& e) { message = std::string("Cannot save thresholds: ") + e.what(); }
		return false;
	}

	std::vector<MapProfile> LoadMapProfiles(const std::filesystem::path& path, std::string& message, bool* trusted)
	{
		if (trusted) *trusted = false;
		try
		{
			if (!std::filesystem::exists(path))
			{
				auto defaults = Parse(kDefaultProfiles);
				std::filesystem::create_directories(path.parent_path());
				csv::Publish(path, kDefaultProfiles, false);
				message = "Created " + text::Path(path);
				if (trusted) *trusted = true;
				return defaults;
			}
			const auto original = ReadProfiles(path);
			auto loaded = Parse(original);
			const int version = json::parse(original).value("profiles_version", 0);
			if (version < kProfilesVersion)
			{
				const auto upgraded = WithThresholdsFrom(original);
				auto next = Parse(upgraded);
				ReplaceProfiles(path, original, upgraded);
				loaded = std::move(next);
				message = "Upgraded map profiles after backing up the original";
			}
			else message = std::format("Loaded {} map profiles from {}", loaded.size(), text::Path(path));
			if (trusted) *trusted = true;
			return loaded;
		}
		catch (const std::exception& e)
		{
			message = std::format("Cannot load {} ({}). Retention paused", text::Path(path), e.what());
			return Parse(kDefaultProfiles);
		}
	}
}
