#include "pch.h"
#include "run/RunTracker.h"
#include "run/Fingerprint.h"

#include "bakkesmod/wrappers/includes.h"
#include "bakkesmod/wrappers/Engine/WorldInfoWrapper.h"
#include "bakkesmod/wrappers/kismet/SequenceObjectWrapper.h"
#include "bakkesmod/wrappers/kismet/SequenceVariableWrapper.h"
#include "bakkesmod/wrappers/kismet/SequenceWrapper.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <ctime>
#include <format>
#include <fstream>
#include <map>

namespace rings
{
	namespace
	{
		constexpr const char* kLevelsFile = "levels.csv";
		constexpr const char* kRunEndsFile = "run_ends.csv";
		constexpr const char* kRunsFile = "runs.csv";

		constexpr const char* kRunsHeader =
			"run_id,date,run_start_time,map,mode,levels_reached,completed,total_time,total_deaths,"
			"air_roll_left_pct,air_roll_right_pct,air_roll_label,excluded,exclusion_reason,time_source,"
			"end_reason,total_time_text,notes,"
			"supersonic_pct,boost_held_pct,boost_active_pct,avg_speed_uus,avg_speed_kmh,airborne_pct";
		constexpr const char* kImportFile = "imported_runs.csv";
		constexpr const char* kImportHeader = "date,map,mode,total_time,deaths,completed,levels_reached,air_roll_label,notes";

		// Fresh histories may legitimately lack either source CSV. Unlike
		// pruning (which requires all three), previews distinguish each absence.
		std::vector<std::string> PreviewStamps(const std::filesystem::path& folder)
		{
			std::vector<std::string> result;
			for (auto name : { kLevelsFile, kRunEndsFile, kImportFile })
			{
				const auto path = folder / name;
				auto stamp = library::FileStamp(path);
				if (stamp.empty() && std::filesystem::exists(path))
					throw std::runtime_error("Cannot verify CSV history for the in-progress run.");
				result.push_back(std::move(stamp));
			}
			return result;
		}

		constexpr double kRetryIntervalS = 2.0;
		// The map timer only shows whole seconds, so allow a little over one second of difference.
		constexpr double kTimerMismatchS = 1.5;
		// Longest gap between two physics ticks that still counts as air time (120 Hz is 0.0083 s).
		constexpr float kMaxAirTickS = 0.1f;
		constexpr double kKmhPerUus = 0.036;
		// How long the final splits of a cleared level stay on the overlay (real seconds).
		constexpr double kClearedShowS = 4.0;

		// Percentages with one decimal, empty when there was no air time.
		std::string Pct(double part, double whole)
		{
			return whole > 0.0 ? std::format("{:.1f}", 100.0 * part / whole) : std::string();
		}

		// active_time (optional), supersonic_pct, boost_held_pct, boost_active_pct,
		// avg_speed_uus, avg_speed_kmh, airborne_pct. Empty values without active time.
		template <typename M>
		std::string MotionFields(const M& m, bool withActive, std::optional<double> savedKmh = std::nullopt)
		{
			std::string text = withActive ? std::format("{:.3f},", m.active) : std::string();
			if (m.active <= 0.0)
				return text + ",,,,,";
			const double speed = m.distance / m.active;
			return text + std::format("{},{},{},{:.0f},{:.1f},{}", Pct(m.supersonic, m.active), Pct(m.boostHeld, m.active),
				Pct(m.boostActive, m.active), speed, savedKmh.value_or(speed * kKmhPerUus), Pct(m.airborne, m.active));
		}

		std::string AirRollLabel(double air, double left, double right, double constantPct)
		{
			if (air <= 0.0)
				return {};
			if (100.0 * left / air >= constantPct)
				return "Constant left";
			if (100.0 * right / air >= constantPct)
				return "Constant right";
			return "Not constant";
		}

		std::string Lower(std::string text)
		{
			std::transform(text.begin(), text.end(), text.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return text;
		}

		std::tm LocalNow()
		{
			std::tm tm{};
			const std::time_t t = std::time(nullptr);
			if (localtime_s(&tm, &t) != 0)
				gmtime_s(&tm, &t);
			return tm;
		}

		std::string FormatTm(const std::tm& tm, const char* format)
		{
			char buffer[64];
			const size_t length = std::strftime(buffer, sizeof(buffer), format, &tm);
			return std::string(buffer, length);
		}

		std::string CsvField(const std::string& text)
		{
			if (text.find_first_of(",\"\r\n") == std::string::npos)
				return text;
			std::string out = "\"";
			for (const char c : text)
			{
				if (c == '"')
					out += '"';
				out += c;
			}
			return out + '"';
		}

		int ToInt(const std::string& text)
		{
			int n{};
			if (!csv::Number(text, n)) throw std::runtime_error("Invalid CSV integer");
			return n;
		}

		double ToDouble(const std::string& text)
		{
			if (text.empty()) return 0.0; // empty optional percentages
			double value{};
			if (!csv::Number(text, value)) throw std::runtime_error("Invalid CSV number");
			return value;
		}

		std::string Seconds3(double seconds)
		{
			return std::format("{:.3f}", seconds);
		}

		// m:ss.mmm, for reading the file in Excel.
		std::string ClockText(double seconds)
		{
			const long long ms = std::llround(std::max(0.0, seconds) * 1000.0);
			return std::format("{}:{:02}.{:03}", ms / 60000, (ms / 1000) % 60, ms % 1000);
		}
	}

	RunTracker::RunTracker(std::shared_ptr<GameWrapper> gameWrapper)
		: gameWrapper(std::move(gameWrapper))
	{
	}

	void RunTracker::SetEnabled(bool value)
	{
		if (enabled == value)
			return;
		if (!value)
			Drop("logging turned off");
		enabled = value;
	}

	void RunTracker::CsvError(const std::string& message)
	{
		if (recorder) recorder->InvalidateRetention();
		if (lastError != message) LOG("Rings ++: CSV history paused. {}", message);
		lastError = message;
		runsDirty = true;
		nextRetryS = RealSeconds() + kRetryIntervalS;
	}

	void RunTracker::BeginCapture(const std::filesystem::path& folder, const std::filesystem::path& journalPath)
	{
		primaryJournal = journalPath;
		startupJournal = journalPath.parent_path() / "csv-startup-pending.json";
		startupFolder = folder.lexically_normal();
	}

	void RunTracker::LoadStartupRows()
	{
		if (startupLoaded) return;
		// Never overwrite an unreadable journal. Prepend recovered rows to
		// anything captured in memory while the file was inaccessible.
		std::vector<csv::Pending> recovered;
		csv::RestorePending(startupJournal, startupFolder, recovered);
		pending.insert(pending.begin(), recovered.begin(), recovered.end());
		startupLoaded = true;
	}

	bool RunTracker::InitializeCsv(const std::filesystem::path& folder)
	{
		try
		{
			LoadStartupRows();
			std::filesystem::path priorFolder;
			std::vector<csv::Pending> prior;
			csv::RestorePending(primaryJournal, priorFolder, prior);
			if (!startupFolder.is_absolute()) startupFolder = folder.lexically_normal();
			if (!pending.empty() || running)
			{
				// Finish the older writer's journal before publishing anything
				// captured during migration. Each journal owns its destination.
				while (!prior.empty())
				{
					csv::Commit(priorFolder, prior.front());
					prior.erase(prior.begin());
					csv::SavePending(primaryJournal, priorFolder, prior);
				}
				csv::SwitchFolder({}, startupFolder);
				if (!pending.empty())
				{
					// Publish before clearing. Commit is idempotent if interrupted
					// between the two checkpoints.
					csv::SavePending(primaryJournal, startupFolder, pending);
					csv::SavePending(startupJournal, startupFolder, {});
				}
				csvFolder = startupFolder;
			}
			else if (!prior.empty())
			{
				csvFolder = priorFolder;
				pending = std::move(prior);
			}
			else
			{
				csv::SwitchFolder({}, folder);
				csvFolder = folder.lexically_normal();
			}
		}
		catch (const std::exception& e)
		{
			CsvError(std::string("CSV startup paused. Preserved pending rows. ") + e.what());
			return false;
		}
		journal = primaryJournal;
		journalDirty = false;
		runsDirty = true;
		FlushPending();
		// The recovered destination is usable even if a requested move fails.
		SetCsvFolder(folder);
		return true;
	}

	bool RunTracker::SetCsvFolder(std::filesystem::path folder)
	{
		if (journal.empty()) return false;
		if (recorder) recorder->InvalidateRetention();
		deferredCsvFolder.reset();
		rejectedFolderFallback.reset();
		try
		{
			if (!folder.is_absolute()) throw std::runtime_error("Choose an absolute CSV folder");
			folder = folder.lexically_normal();
			if (folder == csvFolder) return true;
			if (running || !pending.empty() || journalDirty)
			{
				deferredCsvFolder = std::move(folder);
				LOG("Rings ++: CSV folder change queued until the current run and pending writes finish.");
				return true;
			}
			csv::SwitchFolder(csvFolder, folder);
			csvFolder = std::move(folder);
			runsDirty = true;
			nextRetryS = 0;
			return true;
		}
		catch (const std::exception& e)
		{
			if (!csvFolder.empty()) rejectedFolderFallback = csvFolder;
			LOG("Rings ++: CSV folder unchanged. {}", e.what());
			return false;
		}
	}

	void RunTracker::SetThresholds(const std::string& mapName, std::optional<int> maxDeaths, std::optional<double> maxTimeS, std::optional<int> minLevel)
	{
		if (recorder) recorder->InvalidateRetention();
		for (MapProfile& p : profiles)
			if (p.name == mapName)
			{
				p.maxDeaths = maxDeaths;
				p.maxTimeS = maxTimeS;
				p.minLevel = minLevel;
			}
		if (profile.name == mapName)
		{
			profile.maxDeaths = maxDeaths;
			profile.maxTimeS = maxTimeS;
			profile.minLevel = minLevel;
		}
		runsDirty = true;
	}

	double RunTracker::RealSeconds() const
	{
		using namespace std::chrono;
		return duration<double>(steady_clock::now().time_since_epoch()).count();
	}

	double RunTracker::WorldSeconds(double* scoredPause) const
	{
		if (scoredPause)
			*scoredPause = frameClock.scoredPause;
		ServerWrapper server = gameWrapper->GetCurrentGameState();
		if (!server)
			return useFrameClock || accumulateWorld ? frameClock.seconds : 0.0;
		auto world = server.GetWorldInfo();
		if (!world)
			return useFrameClock || accumulateWorld ? frameClock.seconds : 0.0;
		if (!useFrameClock && !accumulateWorld)
			return world.GetTimeSeconds();
		// Physics and drawing can precede the viewport tick. Project the same
		// sample without committing it twice.
		auto projected = frameClock;
		projected.Advance(world.GetTimeSeconds(), world.GetDeltaSeconds());
		if (scoredPause)
			*scoredPause = projected.scoredPause;
		return projected.seconds;
	}

	void RunTracker::AdvanceFrameClock()
	{
		auto server = gameWrapper->GetCurrentGameState();
		if (server)
		{
			auto world = server.GetWorldInfo();
			if (!world)
				return;
			const float time = world.GetTimeSeconds();
			const float realDelta = world.GetRealDeltaSeconds();
			viewportSteady = RealSeconds();
			// Only the viewport commits paused frames. Physics and drawing may
			// sample the same frame many times. Ignore pauses before the start.
			if (useFrameClock && running && time == frameClock.lastWorld &&
				(gameWrapper->IsPaused() || frameClock.pendingPause > 0.0))
			{
				if (realDelta > 0.f && std::isfinite(realDelta))
					frameClock.pendingPause += realDelta;
			}
			frameClock.Advance(time, world.GetDeltaSeconds());
		}
	}

	void RunTracker::SetAirRollConstantPct(float value)
	{
		airRollConstantPct = value;
		runsDirty = true; // labels of old runs follow the new threshold
	}

	void RunTracker::TrustProfiles(bool value, const std::filesystem::path& path)
	{
		if (recorder) recorder->InvalidateRetention();
		profilePath = path;
		profileStamp = value ? library::FileStamp(path) : std::string{};
	}

	bool RunTracker::ProfilesCurrent()
	{
		if (profileStamp.empty()) return false;
		if (library::FileStamp(profilePath) == profileStamp) return true;
		TrustProfiles(false);
		LOG("Rings ++: profiles changed or unavailable. Check map_profiles.json and restart Rocket League to resume retention.");
		return false;
	}

	void RunTracker::SetProfiles(std::vector<MapProfile> value)
	{
		if (recorder) recorder->InvalidateRetention();
		Drop("map profiles reloaded");
		profiles = std::move(value);
		runsDirty = true; // thresholds may have changed
		for (const MapProfile& p : profiles)
			if (p.maxDeaths || p.maxTimeS || p.minLevel)
				LOG("Rings ++: {} thresholds: max deaths {}, max time {}, min level {}.", p.name,
					p.maxDeaths ? std::to_string(*p.maxDeaths) : "none",
					p.maxTimeS ? ClockText(*p.maxTimeS) : "none",
					p.minLevel ? std::to_string(*p.minLevel) : "none");
	}

	int RunTracker::ReadInt(std::uintptr_t address) const
	{
		return address ? SequenceVariableWrapper(address).GetInt() : 0;
	}

	bool RunTracker::ReadBool(std::uintptr_t address) const
	{
		return address ? SequenceVariableWrapper(address).GetBool() : false;
	}

	std::string RunTracker::ReadText(std::uintptr_t address) const
	{
		if (!address)
			return {};
		SequenceVariableWrapper var(address);
		if (var.IsString())
			return var.GetString();
		if (var.IsInt())
			return std::to_string(var.GetInt());
		if (var.IsBool())
			return var.GetBool() ? "1" : "0";
		if (var.IsFloat())
			return std::format("{:.3f}", var.GetFloat());
		return {};
	}

	// True on the frame any of the profile's finish variables changes.
	bool RunTracker::FinishSignal()
	{
		bool changed = false;
		for (size_t i = 0; i < finishVars.size(); i++)
		{
			std::string value = ReadText(finishVars[i]);
			if (value != finishValues[i])
			{
				finishValues[i] = std::move(value);
				if (!finishValues[i].empty()) changed = true;
			}
		}
		return changed;
	}

	int RunTracker::CurrentDeaths() const
	{
		return profile.deaths == "teleport" ? teleportDeaths : ReadInt(varDeaths);
	}

	// The variables found in discovery all sit directly in the main sequence.
	std::uintptr_t RunTracker::FindVar(SequenceWrapper& main, const std::string& name, VarType type)
	{
		if (name.empty())
			return 0;
		ArrayWrapper<SequenceObjectWrapper> objects = main.GetSequenceObjects();
		const int count = objects.Count();
		for (int i = 0; i < count; i++)
		{
			SequenceObjectWrapper object = objects.Get(i);
			if (object.IsNull())
				continue;
			SequenceVariableWrapper var(object.memory_address);
			const bool typeOk = type == VarType::Int ? var.IsInt()
				: type == VarType::Bool ? var.IsBool()
				: (var.IsInt() || var.IsBool() || var.IsString() || var.IsFloat());
			if (typeOk && var.GetVarName() == name)
				return object.memory_address;
		}
		return 0;
	}

	bool RunTracker::Attach()
	{
		ServerWrapper server = gameWrapper->GetCurrentGameState();
		SequenceWrapper main = server ? gameWrapper->GetMainSequence() : SequenceWrapper(0);
		if (!server || main.IsNull())
		{
			if (sequenceAddress != 0)
				Drop("left the map");
			return false;
		}

		// Underpass swaps can reuse the previous sequence address. After loading,
		// resolve fresh Kismet variables even when that address has not changed.
		if (main.memory_address == blockedAddress)
			return false;
		if (refreshMap)
		{
			refreshMap = false;
			checkedAddress = 0;
			blockedAddress = 0;
		}
		else if (main.memory_address == sequenceAddress)
			return OnRingsMap(); // never read a departing world's variables
		if (sequenceAddress != 0)
		{
			// Reloading the same map gives it a new main sequence too.
			const std::string nowLabel = mapLabelSource ? mapLabelSource() : gameWrapper->GetCurrentMap();
			Drop(Lower(nowLabel) == Lower(mapLabel) ? "reload" : "map changed");
		}
		blockedAddress = 0;
		const bool retry = main.memory_address == checkedAddress;
		const double now = RealSeconds();
		if (retry && now < retryBindingAt) return false;
		retryBindingAt = now + 1.0;
		checkedAddress = main.memory_address;
		const std::string label = mapLabelSource ? mapLabelSource() : gameWrapper->GetCurrentMap();
		// Fingerprint first: it works however the map was loaded. Then the name
		// (switch_map state file for the Underpass swap, else the engine map name).
		const MapProfile* found = nullptr;
		std::string how;
		lastFingerprint = MeasureFingerprint(main);
		for (const MapProfile& p : profiles)
			if (!found && p.fingerprintObjects > 0 && p.fingerprintObjects == lastFingerprint.objects
				&& p.fingerprintVariables == lastFingerprint.variables)
			{
				found = &p;
				how = "fingerprint";
			}
		for (const MapProfile& p : profiles)
			for (const std::string& m : p.match)
				if (!found && !label.empty() && Lower(label) == Lower(m))
				{
					found = &p;
					how = "name";
				}
		if (!found)
		{
			if (!retry) LOG("Rings ++: {} has no map profile, nothing will be logged (fingerprint: {} variables, {} objects).",
				label.empty() ? "this map" : label, lastFingerprint.variables, lastFingerprint.objects);
			return false;
		}
		const MapProfile& p = *found;

		varLevel = FindVar(main, p.levelVar, VarType::Int);
		varTiming = FindVar(main, p.timingVar, VarType::Bool);
		varDeaths = FindVar(main, p.deathsVar, VarType::Int);
		varSeconds = FindVar(main, p.timerSecondsVar, VarType::Int);
		varMinutes = FindVar(main, p.timerMinutesVar, VarType::Int);
		std::string missing;
		if (!varLevel)
			missing += " " + p.levelVar;
		if (!p.timingVar.empty() && !varTiming)
			missing += " " + p.timingVar;
		if (!p.timerSecondsVar.empty() && !varSeconds)
			missing += " " + p.timerSecondsVar;
		if (!p.timerMinutesVar.empty() && !varMinutes)
			missing += " " + p.timerMinutesVar;
		if (p.deaths == "kismet" && !varDeaths)
			missing += " " + p.deathsVar;
		if (!missing.empty())
		{
			varTiming = varLevel = varDeaths = varSeconds = varMinutes = 0;
			if (!retry) LOG("Rings ++: {} is loaded but these variables of its profile were not found:{}. Nothing will be logged.", label, missing);
			return false;
		}
		modeVars.clear();
		for (const auto& [mode, name] : p.modeVars)
			if (const std::uintptr_t address = FindVar(main, name, VarType::Bool))
				modeVars.emplace_back(mode, address);
		finishVars.clear();
		finishValues.clear();
		for (const std::string& name : p.finishVars)
		{
			const std::uintptr_t address = FindVar(main, name, VarType::Any);
			if (!address)
			{
				if (!retry) LOG("Rings ++: finish variable {} not found on {}.", name, p.name);
				return false;
			}
			finishVars.push_back(address);
			finishValues.push_back(ReadText(address));
		}

		if (p.name != mapName)
		{
			// The last run's split and time belong to the previous map.
			clearedLevel = 0;
			hasClearedLevelSplit = hasClearedTotalSplit = false;
			lastRunTime = 0.0;
		}
		profile = p;
		sequenceAddress = main.memory_address;
		++bindingId;
		mapName = p.name;
		useFrameClock = mapName == "Speed Rings 3";
		// Neon runs are long enough for the world's float accumulator to
		// round each frame in the same direction at a fixed frame cap.
		accumulateWorld = mapName == "Neon Heights Rings";
		manualReset = false;
		frameClock = {};
		if (useFrameClock || accumulateWorld)
		{
			auto world = server.GetWorldInfo();
			if (world)
				frameClock.lastWorld = world.GetTimeSeconds();
		}
		mapLabel = label;
		// If the plugin is loaded in the middle of a run, wait for the next run start.
		lastTiming = ReadBool(varTiming);
		lastLevel = ReadInt(varLevel);
		lastDeaths = CurrentDeaths();
		lastWorld = WorldSeconds();
		running = false;
		carAddress = 0;
		hasLastLocation = false;
		armed = lastLevel == 1;
		LOG("Rings ++: {} detected by {}. Logging starts when level 1 begins{}.", mapName, how,
			p.startGateY ? " (crossing the start ramp)" :
			p.start == "takeoff" ? (p.hasStartPoint ? " (takeoff from the start ramp)" : " (first takeoff)") : "");
		return true;
	}

	// No Kismet reads here: the map may already be unloading.
	void RunTracker::Drop(const std::string& reason)
	{
		if (running)
			EndRun(reason, false, lastLevel, lastWorld, lastDeaths);
		sequenceAddress = 0;
		checkedAddress = 0;
		varTiming = varLevel = varDeaths = varSeconds = varMinutes = 0;
		modeVars.clear();
		finishVars.clear();
		finishValues.clear();
		running = false;
		armed = false;
		carAddress = 0;
		hasLastLocation = false;
	}

	void RunTracker::OnMapUnload()
	{
		// Keep only the sequence identity and the last sampled values. Attach
		// classifies the exit once it can distinguish a reload from a map change.
		refreshMap = true;
		if (sequenceAddress || checkedAddress)
			blockedAddress = sequenceAddress ? sequenceAddress : checkedAddress;
		varTiming = varLevel = varDeaths = varSeconds = varMinutes = 0;
		modeVars.clear();
		finishVars.clear();
		finishValues.clear();
		ClearRacedGhost();
	}

	void RunTracker::OnPluginUnload()
	{
		Drop("plugin stopped");
		FlushPending();
	}

	std::string RunTracker::ReadMode() const
	{
		for (const auto& [mode, address] : modeVars)
			if (ReadBool(address))
				return mode;
		return "Default";
	}

	void RunTracker::OnPhysicsTick(CarWrapper car, const ControllerInput* input)
	{
		if (!enabled || refreshMap || sequenceAddress == 0 || car.IsNull())
			return;
		CarWrapper local = gameWrapper->GetLocalCar();
		if (local.IsNull() || local.memory_address != car.memory_address)
			return;

		double scoredPause = 0.0;
		const double worldNow = WorldSeconds(&scoredPause);
		const double paused = std::max(0.0, scoredPause - lastTickPause);
		lastTickPause = scoredPause;
		const Vector location = car.GetLocation();
		const bool onGround = car.IsOnGround();
		// Recording and live stats use the same physics sample.
		const Vector velocity = car.GetVelocity();
		const bool held = input && (input->HoldingBoost || input->ActivateBoost);
		const bool recordingFrame = running && recorder && recorder->Recording();
		const bool frozen = running && car.GetbFrozen();
		const auto boostActive = [&]() {
			if (!held)
				return false;
			auto boost = car.GetBoostComponent();
			return !boost.IsNull() && boost.GetbActive();
		};
		bool supersonic = false, boosting = false;

		GhostFrame f;
		MotionInterval motion{};
		if (running)
		{
			f.time = worldNow - runStartWorld;
			f.pauseBefore = paused;
			f.location[0] = location.X; f.location[1] = location.Y; f.location[2] = location.Z;
			f.velocity[0] = velocity.X; f.velocity[1] = velocity.Y; f.velocity[2] = velocity.Z;
			if (frozen) f.flags |= GhostFlag::Frozen;
			if (car.memory_address != carAddress) f.flags |= GhostFlag::CarReplaced;
			GhostFrame sample = f;
			RoundMotionFrame(sample);
			motion = ActiveMotion(motionPrevious, sample, profile.teleportMinDistance, settling);
			motionPrevious = sample;
		}
		if (recordingFrame)
		{
			supersonic = car.GetbSuperSonic() != 0;
			boosting = boostActive();
			const Rotator rotation = car.GetRotation();
			const Vector angular = car.GetAngularVelocity();
			f.rotation[0] = rotation.Pitch; f.rotation[1] = rotation.Yaw; f.rotation[2] = rotation.Roll;
			f.angularVelocity[0] = angular.X; f.angularVelocity[1] = angular.Y; f.angularVelocity[2] = angular.Z;
			if (input)
			{
				f.throttle = input->Throttle; f.steer = input->Steer; f.pitch = input->Pitch;
				f.yaw = input->Yaw; f.roll = input->Roll;
				if (input->Jump) f.flags |= GhostFlag::Jump;
				if (input->Handbrake) f.flags |= GhostFlag::Handbrake;
			}
			if (held) f.flags |= GhostFlag::BoostHeld;
			if (boosting) f.flags |= GhostFlag::BoostActive;
			if (onGround) f.flags |= GhostFlag::OnGround;
			if (supersonic) f.flags |= GhostFlag::Supersonic;
			recorder->AddFrame(f);
		}

		// A new car object (first car, or the game replaced the car after it fell out
		// of the world) jumps to a spawn point: not a death, and no takeoff either.
		if (car.memory_address != carAddress)
		{
			carAddress = car.memory_address;
			lastLocation = location;
			lastTickWorld = worldNow;
			lastOnGround = onGround;
			hasLastLocation = true;
			return;
		}

		bool teleported = false;
		if (hasLastLocation && worldNow > lastTickWorld)
		{
			const float dx = location.X - lastLocation.X, dy = location.Y - lastLocation.Y, dz = location.Z - lastLocation.Z;
			teleported = std::sqrt(dx * dx + dy * dy + dz * dz) > profile.teleportMinDistance;
		}

		// Air roll: share of airborne time with air roll left (Roll -1) or right (+1)
		// held. Ground time is not counted. A long gap between ticks (car replaced,
		// loading) is skipped. Keep the active part of the first tick after resume.
		const double dt = worldNow - lastTickWorld - paused;

		// Speed and boost, every surface. A respawn leaves the car still for a moment
		// (or keeps its speed, seen in discovery): that wait and the respawn tick itself
		// are not active time, nor are frozen frames, pauses or long gaps between ticks.
		if (motion.seconds > 0.)
		{
			if (!recordingFrame)
			{
				supersonic = car.GetbSuperSonic() != 0;
				boosting = boostActive();
			}
			for (Motion* m : { &levelMotion, &runMotion })
			{
				m->active += motion.seconds;
				m->distance += motion.speed * motion.seconds;
				if (supersonic)
					m->supersonic += motion.seconds;
				if (held)
					m->boostHeld += motion.seconds;
				if (boosting)
					m->boostActive += motion.seconds;
				if (!onGround)
					m->airborne += motion.seconds;
			}
		}

		if (running && !teleported && !onGround && dt > 0.f && dt <= kMaxAirTickS)
		{
			levelAir.air += dt;
			runAir.air += dt;
			if (input && input->Roll < -0.5f)
			{
				levelAir.left += dt;
				runAir.left += dt;
			}
			else if (input && input->Roll > 0.5f)
			{
				levelAir.right += dt;
				runAir.right += dt;
			}
		}

		const auto crossing = profile.startGateY && hasLastLocation && dt > 0.f
			? StartCrossing(lastLocation.Y, location.Y, *profile.startGateY) : std::nullopt;
		lastLocation = location;
		lastTickWorld = worldNow;
		hasLastLocation = true;

		if (teleported)
		{
			// Speed Rings 3 keeps counting until the next forward ramp crossing.
			// Keep the death and the drive back in the failed attempt.
			if (running && profile.deaths == "teleport")
			{
				teleportDeaths++;
				if (lastLevel == 1 && profile.startGateY && mapName == "Speed Rings 3")
					armed = true;
				lastDeaths = teleportDeaths;
				lastWorld = worldNow;
				viewportSteady = RealSeconds();
				if (recorder)
					recorder->Death(lastLevel);
			}
			else if (!running && lastLevel == 1)
				armed = true;
			lastOnGround = onGround;
			return;
		}

		const bool startEvent = profile.startGateY ? crossing.has_value() : lastOnGround && !onGround;
		if (profile.start == "takeoff" && armed && lastLevel == 1 && startEvent)
		{
			// Ignore crossings or takeoffs outside the start ramp.
			bool atStart = true;
			if (profile.hasStartPoint)
			{
				const float dx = location.X - profile.startPoint[0];
				const float dy = location.Y - profile.startPoint[1];
				const float dz = location.Z - profile.startPoint[2];
				atStart = std::sqrt(dx * dx + dy * dy + dz * dz) <= profile.startRadius;
			}
			if (atStart)
			{
				armed = false;
				const double startWorld = crossing ? worldNow - dt * (1.f - *crossing) : worldNow;
				viewportSteady = RealSeconds() - (worldNow - startWorld);
				if (running)
					EndRun("level 1 restart", false, lastLevel, startWorld, teleportDeaths);
				StartRun(startWorld);
			}
		}
		lastOnGround = onGround;
	}

	void RunTracker::OnFrame()
	{
		SampleFrame();
		startTouch = finishTouch = false;
		if (journal.empty())
		{
			if (journalDirty && RealSeconds() >= nextRetryS) FlushPending();
			return;
		}
		PollHistory();
		if ((journalDirty || !pending.empty() || runsDirty) && RealSeconds() >= nextRetryS)
		{
			FlushPending();
			if (runsDirty && pending.empty() && !journalDirty)
				RebuildRuns();
			if (journalDirty || !pending.empty() || runsDirty)
				nextRetryS = RealSeconds() + kRetryIntervalS;
		}

		if (deferredCsvFolder && !running && pending.empty() && !journalDirty)
			SetCsvFolder(std::move(*deferredCsvFolder));
	}

	void RunTracker::OnTrainingReset()
	{
		if (!OnRingsMap() || !gameWrapper->IsInFreeplay() ||
			gameWrapper->GetMainSequence().memory_address != sequenceAddress) return;
		if (running && AtCheckpoint(lastLevel, ReadInt(varLevel), !varTiming || ReadBool(varTiming)))
		{
			// Keep the original start, split baseline and recording. The normal
			// physics/map samples still own respawn and death detection.
			checkpointReset = true;
			LOG("Rings ++: checkpoint reset on level {}, continuing run {} at {:.3f} s.",
				lastLevel, runId, RunTimeNow());
			return;
		}
		if (running)
		{
			viewportSteady = RealSeconds();
			const double now = WorldSeconds();
			SampleTimer(now);
			const int observed = CurrentDeaths();
			const auto t = DecideTransition(lastLevel, lastLevel, 0, true, false, lastDeaths, observed);
			if (recorder && profile.deaths == "kismet")
				for (int i = lastDeaths; i < t.deaths; ++i) recorder->Death(lastLevel);
			EndRun("training reset", false, lastLevel, now, t.deaths);
		}
		// ResetTraining can move only the car on a Kismet-timed map.
		// Never restart an attempt halfway through the map's existing timer.
		manualReset = profile.start == "timing_var" && ReadBool(varTiming);
		armed = true;
		carAddress = 0;
		hasLastLocation = false;
	}

	void RunTracker::SampleFrame()
	{
		if (!enabled || !Attach())
			return;

		const bool timing = ReadBool(varTiming);
		const int level = ReadInt(varLevel);
		const int deaths = CurrentDeaths();
		if (!timing) manualReset = false;
		if (useFrameClock || accumulateWorld)
			AdvanceFrameClock();
		else
			viewportSteady = RealSeconds();
		const double worldNow = useFrameClock || accumulateWorld ? frameClock.seconds : WorldSeconds();
		if (running) SampleTimer(worldNow);
		const bool finished = FinishSignal();
		if (checkpointReset)
		{
			checkpointReset = false;
			if (running && !AtCheckpoint(lastLevel, level, !varTiming || timing))
			{
				// A full reset on the final level must not become a scored finish.
				EndRun("training reset", false, lastLevel, worldNow, lastDeaths);
				manualReset = profile.start == "timing_var" && timing;
				armed = true;
				carAddress = 0;
				hasLastLocation = false;
			}
		}
		// SetVehicleInput can go quiet during a respawn even while viewport
		// ticks continue. Use a real local car sample, never invented poses
		// or backfilled timestamps. Exclude pause catch-up and level changes.
		if (running && profile.deaths == "teleport" && !finished && !finishTouch &&
			level == lastLevel && !gameWrapper->IsPaused() &&
			worldNow - lastTickWorld - (frameClock.scoredPause - lastTickPause) > 0.05)
		{
			auto car = gameWrapper->GetLocalCar();
			if (!car.IsNull())
			{
				const auto input = car.GetInput();
				OnPhysicsTick(car, &input);
			}
		}
		const bool touches = touchBinding && touchBinding == SpeedTimerBinding();
		if (touches && finishTouch && running && lastLevel == 14)
		{
			OnSpeedTimerTouch(false);
			finishTouch = false;
		}
		if (running)
		{
			const auto t = DecideTransition(lastLevel, level, profile.finalLevel,
				varTiming && !timing && lastTiming, finished, lastDeaths, deaths);
			if (recorder && profile.deaths == "kismet")
				for (int count = lastDeaths; count < t.deaths; ++count)
					recorder->Death(lastLevel);
			lastDeaths = t.deaths;
			if (t.clear)
				LevelCleared(lastLevel, worldNow, t.deaths, t.end != nullptr);
			if (t.end)
				EndRun(t.end, t.complete, t.clear && !t.complete ? level : lastLevel, worldNow, t.deaths);
		}

		if (profile.start == "timing_var" && !manualReset && !running && timing && !lastTiming && level == 1)
		{
			StartRun(worldNow);
			if (running && profile.deaths == "kismet" && deaths > 0 && deaths <= 256)
			{
				lastDeaths = deaths;
				if (recorder)
					for (int i = 0; i < deaths; ++i) recorder->Death(1);
			}
		}
		// Takeoff maps: the map going back to level 1 (a reset) allows a new run.
		if (profile.start == "takeoff" && !running && level == 1 && lastLevel != 1)
			armed = true;

		lastTiming = timing;
		lastLevel = level;
		if (!running) lastDeaths = deaths;
		lastWorld = worldNow;
		if (touches && finishTouch && running && level == 14)
			OnSpeedTimerTouch(false);
		if (touches && startTouch)
			OnSpeedTimerTouch(true);
	}

	// Called during OnFrame, using the same accumulated sample as the
	// recorder and ghost. The ramp and level reset remain independent fallbacks.
	void RunTracker::OnSpeedTimerTouch(bool start)
	{
		if (!SpeedTimerBinding() || !gameWrapper->IsInFreeplay())
			return;
		auto car = gameWrapper->GetLocalCar();
		if (car.IsNull())
			return;
		const auto location = car.GetLocation();
		const double now = frameClock.seconds;
		if (start)
		{
			// Ignore reverse crossings, duplicate notifications and remote cars.
			if (!armed || lastLevel != 1 || car.GetVelocity().Y >= 0.f ||
				(location - Vector{ -6774.f, -11100.f, 952.f }).magnitude() > 2000.f)
				return;
			armed = false;
			if (running)
				EndRun("level 1 restart", false, 1, now, teleportDeaths);
			StartRun(now, true);
			return;
		}
		// Finish immediately so the return teleport and the map's delay never
		// enter the frame stream, motion stats or death counter.
		if (!running || lastLevel != 14 ||
			(location - Vector{ -29729.03f, -22657.06f, 7108.f }).magnitude() > 2000.f)
			return;
		LevelCleared(lastLevel, now, teleportDeaths, true);
		EndRun("completed", true, lastLevel, now, teleportDeaths);
	}

	void RunTracker::SampleTimer(double world)
	{
		if (varMinutes && varSeconds)
			timerReading.Sample(ReadInt(varMinutes), ReadInt(varSeconds), viewportSteady, world - runStartWorld);
	}

	void RunTracker::StartRun(double worldNow, bool triggerStart)
	{
		if (journal.empty())
			gameWrapper->Toast("Rings ++", "Run started. CSV history is paused. Check F6 for pending rows.", "default", 5.f);
		runStartWorld = worldNow;
		timerReading = {};
		clockTrace.clear();
		SampleTimer(worldNow);
		const std::tm now = LocalNow();
		try { runId = csv::AttemptId(FormatTm(now, "%Y%m%d-%H%M%S")); }
		catch (const std::exception& e) { CsvError(e.what()); return; }
		++runGeneration;
		runDate = FormatTm(now, "%Y-%m-%d");
		runStartTime = FormatTm(now, "%H:%M:%S");
		runMode = ReadMode();
		// The replay baseline and live first interval both begin at elapsed zero.
		motionPrevious = {};
		if (hasLastLocation)
		{
			lastTickWorld = worldNow;
			motionPrevious.location[0] = lastLocation.X;
			motionPrevious.location[1] = lastLocation.Y;
			motionPrevious.location[2] = lastLocation.Z;
		}
		lastTickPause = frameClock.scoredPause;
		levelStartWorld = worldNow;
		deathsAtLevelStart = 0; // the map resets its counter to 0 at this moment
		teleportDeaths = 0;
		lastDeaths = 0;
		lastWorld = worldNow;
		levelsWritten = 0;
		levelAir = {};
		runAir = {};
		levelMotion = {};
		runMotion = {};
		settling = false;
		clearedLevel = 0;
		hasClearedLevelSplit = hasClearedTotalSplit = false;
		lastRunTime = 0.0;
		running = true;
		if (recorder)
		{
			nlohmann::json header = {
				{ "map", mapName },
				{ "fingerprint", { { "variables", lastFingerprint.variables }, { "objects", lastFingerprint.objects } } },
				{ "map_file_hash", nullptr }, // Reserved for map version checks
				{ "run_id", runId }, { "date", runDate }, { "start_time", runStartTime }, { "mode", runMode },
				{ "time_source", profile.clock },
				{ "recording", { { "teleport_min_distance", profile.teleportMinDistance } } } };
			if (accumulateWorld) header["recording"]["clock"] = "world_delta";
			if (triggerStart) header["speed_trigger_start"] = true;
			else if (useFrameClock) header["speed_ramp_start"] = true;
			if (hasLastLocation)
				header["recording"]["previous_location"] = { lastLocation.X, lastLocation.Y, lastLocation.Z };
			recorder->Begin(std::move(header), gameWrapper->GetLocalCar());
		}
		LOG("Rings ++: run {} started on {} ({}).", runId, mapName, runMode);
		ScheduleHistory(); // derived in-progress row
	}

	void RunTracker::LevelCleared(int level, double worldNow, int deathsNow, bool endingRun)
	{
		const double levelTime = worldNow - levelStartWorld;
		const double cumulative = worldNow - runStartWorld;
		const int levelDeaths = deathsNow - deathsAtLevelStart;
		if (timerReading.valid && std::abs(cumulative - timerReading.lastValid) > kTimerMismatchS)
			clockTrace.push_back(std::format("plugin time {:.3f} s differs from the map timer {} s at level {}.",
				cumulative, timerReading.lastValid, level));

		const auto motion = MotionFields(levelMotion, true);
		Queue(kLevelsFile, std::format("{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}",
			runId, runDate, runStartTime, CsvField(mapName), CsvField(runMode), level,
			Seconds3(levelTime), Seconds3(cumulative), levelDeaths, deathsNow, profile.clock,
			ClockText(levelTime), ClockText(cumulative),
			Seconds3(levelAir.air), Pct(levelAir.left, levelAir.air), Pct(levelAir.right, levelAir.air),
			motion));

		levelsWritten++;
		if (recorder)
			recorder->LevelCleared({ { "level", level }, { "level_time", levelTime }, { "cumulative_time", cumulative },
				{ "level_deaths", levelDeaths }, { "cumulative_deaths", deathsNow },
				{ "stats", motion },
				{ "stats_columns", "active_time,supersonic_pct,boost_held_pct,boost_active_pct,avg_speed_uus,avg_speed_kmh,airborne_pct" } });
		levelAir = {};
		levelMotion = {};

		// Splits against the PB run (and gold splits) before this run can become the
		// new PB or set a new gold.
		clearedLevel = level;
		clearedAtS = RealSeconds();
		clearedLevelTime = levelTime;
		clearedTotal = cumulative;
		const SplitChoice shown = Splits(level);
		clearedChoice = shown;
		clearedGhostTime = shown.vsGhost ? racedGhost->Duration() : 0.0;
		clearedGhostCompleted = shown.vsGhost && racedGhost->completed;
		const auto ref = splitPbs.find(mapName);
		clearedRefId = ref == splitPbs.end() ? std::string{} : ref->second.runId;
		clearedRefTime = ref == splitPbs.end() ? 0.0 : ref->second.total;
		hasClearedLevelSplit = shown.hasLevel;
		clearedLevelDelta = levelTime - shown.level;
		hasClearedTotalSplit = shown.hasTotal;
		clearedTotalDelta = cumulative - shown.total;
		levelStartWorld = worldNow;
		deathsAtLevelStart = deathsNow;
		// EndRun follows a final clear immediately. Flush both source rows
		// as usual, then rebuild the derived CSV and references just once.
		if (!endingRun)
			ScheduleHistory();
	}

	void RunTracker::EndRun(const std::string& reason, bool completed, int levelsReached, double worldNow, int deathsNow)
	{
		if (!running)
			return;
		for (const auto& line : clockTrace) LOG("Rings ++: clocks {} {}", runId, line);
		clockTrace.clear();
		running = false;
		checkpointReset = false;
		frameClock.pendingPause = 0.0;
		const double total = std::max(0.0, static_cast<double>(worldNow - runStartWorld));
		lastRunTime = total;
		if (completed)
			++finishedRuns;
		Queue(kRunEndsFile, std::format("{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}",
			runId, runDate, runStartTime, CsvField(mapName), CsvField(runMode), CsvField(reason), completed ? 1 : 0,
			levelsReached, Seconds3(total), deathsNow, profile.clock,
			Seconds3(runAir.air), Pct(runAir.left, runAir.air), Pct(runAir.right, runAir.air),
			MotionFields(runMotion, true)));
		LOG("Rings ++: run {} {} at level {}, time {}, {} deaths, air roll left {}% right {}% of {} s in the air. "
			"Supersonic, boost held, boost active, uu/s, km/h, airborne: {}.", runId,
			completed ? std::string("completed") : "ended (" + reason + ")", levelsReached, ClockText(total), deathsNow,
			Pct(runAir.left, runAir.air), Pct(runAir.right, runAir.air), Seconds3(runAir.air), MotionFields(runMotion, false));
		// A locked or incomplete CSV can hide a PB or a gold. Save the recording
		// as usual, but skip pruning until a future run ends with reliable history.
		std::set<std::string> candidates;
		const bool pruning = !journal.empty() && recorder && *recorder->keepMode > 0 && reason != "map profiles reloaded" &&
			reason != "missed level transitions" && reason != "death counter jump" && reason != "death counter reset" &&
			!deferredCsvFolder && ProfilesCurrent();
		const auto before = pruning ? RunRecorder::HistoryStamps(csvFolder) : std::vector<std::string>{};
		const bool allowRetention = RebuildRuns(pruning ? &candidates : nullptr) && !before.empty() &&
			before == RunRecorder::HistoryStamps(csvFolder);
		if (recorder)
		{
			recorder->SetRetentionCandidates(std::move(candidates));
			if (allowRetention && *recorder->keepMode > 0)
				recorder->SetEligibleRecordings(eligibleGhosts);
			recorder->End({ { "end_reason", reason }, { "completed", completed }, { "levels_reached", levelsReached },
				{ "total_time", total }, { "deaths", deathsNow }, { "stats", MotionFields(runMotion, true) } },
				keepRuns[mapName], allowRetention, csvFolder, before);
		}
	}

	void RunTracker::Queue(const std::string& file, const std::string& line)
	{
		if (recorder) recorder->InvalidateRetention();
		pending.push_back({ file, line });
		journalDirty = true;
		FlushPending();
	}

	void RunTracker::FlushPending()
	{
		if (pending.empty() && !journalDirty) return;
		if (journal.empty())
		{
			if (!journalDirty) return;
			try
			{
				LoadStartupRows();
				csv::SavePending(startupJournal, startupFolder, pending);
				journalDirty = false;
			}
			catch (const std::exception& e)
			{
				if (lastError != e.what())
					gameWrapper->Toast("Rings ++", "CSV rows are only in memory. Check F6 before exiting.", "default", 10.f);
				CsvError(e.what());
			}
			return;
		}
		try
		{
			// Checkpoint each flushed prefix before advancing. At most the front
			// row can have a torn tail on restart.
			if (journalDirty)
			{
				csv::SavePending(journal, csvFolder, pending);
				journalDirty = false;
			}
			while (!pending.empty())
			{
				csv::Commit(csvFolder, pending.front());
				pending.erase(pending.begin());
				journalDirty = true;
				csv::SavePending(journal, csvFolder, pending);
				journalDirty = false;
			}
			lastError.clear();
		}
		catch (const std::exception& e) { CsvError(e.what()); }
	}

	bool RunTracker::RebuildRuns(std::set<std::string>* retentionCandidates)
	{
		++historyGeneration; // a final or explicit rebuild supersedes any preview
		historyRequested = false;
		if (retentionCandidates) retentionCandidates->clear();
		if (journalDirty || csvFolder.empty() || journal.empty()) return false;
		try
		{
			const bool ok = BuildHistory(retentionCandidates);
			if (ok) lastError.clear();
			return ok;
		}
		catch (const std::exception& e)
		{
			if (retentionCandidates) retentionCandidates->clear();
			CsvError(e.what());
			return false;
		}
	}

	bool RunTracker::BuildHistory(std::set<std::string>* retentionCandidates)
	{
		if (retentionCandidates)
			retentionCandidates->clear();
		if (!pending.empty())
		{
			runsDirty = true; // OnFrame rebuilds after the queued lines are saved.
			return false;
		}
		const auto importPath = csvFolder / kImportFile;
		if (!std::filesystem::exists(importPath))
			csv::Publish(importPath, std::string(kImportHeader) + "\r\n", false);
		PublishHistory(CalculateHistory(HistorySnapshot(), retentionCandidates));
		return true;
	}

	RunTracker::HistoryInput RunTracker::HistorySnapshot() const
	{
		return { csvFolder, profiles, mapName, runId, runDate, runStartTime, runMode,
			profile.clock, airRollConstantPct, running };
	}

	void RunTracker::ScheduleHistory()
	{
		++historyGeneration;
		historyRequested = true;
	}

	void RunTracker::PollHistory()
	{
		try
		{
			if (historyTask.valid())
			{
				if (historyTask.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
				if (historySubmitted != historyGeneration || !running || runsDirty || journalDirty || !pending.empty())
				{
					// Discard errors too. This snapshot no longer describes the source files.
					historyTask = {};
				}
				else
				{
					auto result = historyTask.get();
					if (result.stamps == PreviewStamps(csvFolder))
						PublishHistory(std::move(result));
					else
						ScheduleHistory();
				}
			}
			if (!historyRequested || !running || runsDirty || journalDirty || !pending.empty()) return;
			historySubmitted = historyGeneration;
			historyRequested = false;
			historyTask = std::async(std::launch::async, [](HistoryInput input) {
				auto stamps = PreviewStamps(input.csvFolder);
				auto result = CalculateHistory(input, nullptr);
				result.stamps = std::move(stamps);
				return result;
			}, HistorySnapshot());
		}
		catch (const std::exception& e) { CsvError(e.what()); }
	}

	RunTracker::HistoryResult RunTracker::CalculateHistory(const HistoryInput& input,
		std::set<std::string>* retentionCandidates)
	{
		const auto& [csvFolder, profiles, mapName, runId, runDate, runStartTime, runMode,
			clock, airRollConstantPct, running] = input;
		const auto history = csv::ReadHistory(csvFolder);
		struct Run
		{
			std::string id, date, start, map, mode, timeSource = "map";
			int levelsCleared = 0;
			double cumulative = 0.0;
			int deaths = 0;
			bool hasEnd = false;
			std::string endReason;
			bool completed = false;
			int levelsReached = 0;
			double endTotal = 0.0;
			int endDeaths = 0;
			AirRoll levelsAir;  // summed from levels.csv
			bool hasEndAir = false;
			AirRoll endAir;     // from run_ends.csv, includes the level the run ended on
			Motion levelsMotion; // summed from levels.csv
			bool hasEndMotion = false;
			std::optional<double> endKmh;
			Motion endMotion;    // from run_ends.csv, includes the level the run ended on
			std::map<int, double> levelCumulative; // level -> cumulative time
			std::map<int, double> levelTimes;      // level -> time on that level
			// Runs from imported_runs.csv: times from before the plugin, no level data.
			bool imported = false;
			bool hasDeaths = true;
			std::string importLabel;
			std::string notes;
		};
		// Seconds of air roll from a level or run line: air_time and the two percentages.
		const auto readAir = [](const std::vector<std::string>& f, size_t first, AirRoll& out)
		{
			if (f.size() < first + 3 || f[first].empty())
				return false;
			const double air = ToDouble(f[first]);
			out.air += air;
			out.left += air * ToDouble(f[first + 1]) / 100.0;
			out.right += air * ToDouble(f[first + 2]) / 100.0;
			return true;
		};
		// Seconds and distance back from a level or run line: active_time and the six
		// stats after it. Run values are then time weighted across levels.
		const auto readMotion = [](const std::vector<std::string>& f, size_t first, Motion& out)
		{
			if (f.size() < first + 7 || f[first].empty())
				return false;
			const double active = ToDouble(f[first]);
			out.active += active;
			out.supersonic += active * ToDouble(f[first + 1]) / 100.0;
			out.boostHeld += active * ToDouble(f[first + 2]) / 100.0;
			out.boostActive += active * ToDouble(f[first + 3]) / 100.0;
			out.distance += active * ToDouble(f[first + 4]);
			out.airborne += active * ToDouble(f[first + 6]) / 100.0;
			return true;
		};
		std::set<std::string> eligible;
		bool ambiguousHistory = false;
		std::map<std::string, Run> runs; // run ids sort by start time

		for (const auto& f : history.levels)
		{
			Run& r = runs[f[0]];
			if (!r.map.empty() && r.map != f[3]) ambiguousHistory = true;
			r.id = f[0]; r.date = f[1]; r.start = f[2]; r.map = f[3]; r.mode = f[4]; r.timeSource = f[10];
			const int level = ToInt(f[5]);
			if (r.levelTimes.contains(level) || level <= 0 || r.id.empty()) ambiguousHistory = true;
			readAir(f, 13, r.levelsAir);
			readMotion(f, 16, r.levelsMotion);
			r.levelCumulative[level] = ToDouble(f[7]);
			r.levelTimes[level] = ToDouble(f[6]);
			if (level >= r.levelsCleared)
			{
				r.levelsCleared = level;
				r.cumulative = ToDouble(f[7]);
				r.deaths = ToInt(f[9]);
			}
		}
		for (const auto& f : history.ends)
		{
			Run& r = runs[f[0]];
			if (r.hasEnd || f[0].empty() || (!r.map.empty() && r.map != f[3])) ambiguousHistory = true;
			r.id = f[0]; r.date = f[1]; r.start = f[2]; r.map = f[3]; r.mode = f[4]; r.timeSource = f[10];
			r.hasEnd = true;
			r.endReason = f[5];
			r.completed = f[6] == "1";
			r.levelsReached = ToInt(f[7]);
			r.endTotal = ToDouble(f[8]);
			r.endDeaths = ToInt(f[9]);
			r.endAir = {};
			r.hasEndAir = readAir(f, 11, r.endAir);
			r.endMotion = {};
			r.hasEndMotion = readMotion(f, 14, r.endMotion);
			// The two speed columns were rounded independently. Converting the
			// integer uu/s again can change the last digit of the saved km/h.
			r.endKmh.reset();
			if (r.hasEndMotion && !f[19].empty())
			{
				const auto& field = f[19];
				const auto end = field.data() + field.size();
				double kmh = 0.0;
				const auto parsed = std::from_chars(field.data(), end, kmh);
				if (parsed.ec == std::errc{} && parsed.ptr == end && std::isfinite(kmh) && kmh >= 0.0)
					r.endKmh = kmh;
			}
		}
		// imported_runs.csv: runs from before the plugin, written by the user (or a
		// conversion of an old spreadsheet). Never written by the plugin except to
		// create it with its header. Columns:
		// date,map,mode,total_time,deaths,completed,levels_reached,air_roll_label,notes
		{
			std::map<std::string, int> perDate;
			for (const auto& f : history.imports)
			{
				const std::string date = f[0];
				const double total = csv::Clock(f[3]).value();
				// Ids sort by date with the logged runs: 20261022-imp001.
				const int n = ++perDate[date];
				const std::string id = std::format("{}{}{}-imp{:03}", date.substr(0, 4), date.substr(5, 2), date.substr(8, 2), n);
				if (runs.contains(id)) throw std::runtime_error("Imported run ID conflicts with recorded history: " + id);
				Run& r = runs[id];
				r.id = id;
				r.date = date;
				r.map = f[1];
				r.mode = f.size() > 2 && !f[2].empty() ? f[2] : "Default";
				r.timeSource = "import";
				r.imported = true;
				r.hasEnd = true;
				r.endReason = "imported";
				r.endTotal = total;
				r.hasDeaths = f.size() > 4 && !f[4].empty();
				r.endDeaths = r.hasDeaths ? ToInt(f[4]) : 0;
				r.completed = !(f.size() > 5 && f[5] == "0");
				r.levelsReached = f.size() > 6 && !f[6].empty() ? ToInt(f[6]) : 0;
				if (r.levelsReached == 0 && r.completed)
					for (const MapProfile& p : profiles)
						if (p.name == r.map)
							r.levelsReached = p.finalLevel;
				r.importLabel = f.size() > 7 ? f[7] : "";
				r.notes = f.size() > 8 ? f[8] : "";
			}
		}
		// The run in progress is shown even before its first level is cleared.
		if (running && runs.find(runId) == runs.end())
		{
			Run& r = runs[runId];
			r.timeSource = clock;
			r.id = runId; r.date = runDate; r.start = runStartTime; r.map = mapName; r.mode = runMode;
		}

		std::string text = std::string(kRunsHeader) + "\r\n";
		std::map<std::string, Pb> newPbs;      // fastest run, imported runs included
		std::map<std::string, Pb> newSplitPbs; // fastest run with level times, for splits
		std::map<std::string, std::vector<double>> newGolds;
		std::map<std::string, std::vector<std::set<std::string>>> newGoldRuns;
		for (const auto& [id, r] : runs)
		{
			// A different CSV folder may contain only part of this map's history.
			// Never prune a recording without its end row and all cleared levels.
			if (!ambiguousHistory && retentionCandidates && r.map == mapName && !r.imported && r.hasEnd && r.levelsReached > 0)
			{
				const int expected = r.levelsReached - (r.completed ? 0 : 1);
				if (r.levelsCleared == expected && r.levelTimes.size() == static_cast<size_t>(expected)
					&& (expected == 0 || r.levelTimes.begin()->first == 1))
					retentionCandidates->insert(id);
			}
			std::string reason;
			int reached;
			double total;
			int deaths;
			if (r.hasEnd)
			{
				reason = r.endReason;
				reached = r.levelsReached;
				total = r.endTotal;
				deaths = r.endDeaths;
			}
			else
			{
				reason = (running && id == runId) ? "in progress" : "game closed";
				reached = r.levelsCleared + 1;
				total = r.cumulative;
				deaths = r.deaths;
			}
			const AirRoll& air = r.hasEndAir ? r.endAir : r.levelsAir;

			// Thresholds of the map's profile, checked on every rebuild so that a
			// changed limit applies to old runs too.
			std::string exclusion;
			for (const MapProfile& p : profiles)
			{
				if (p.name != r.map)
					continue;
				const auto add = [&exclusion](const std::string& part) { exclusion += (exclusion.empty() ? "" : "; ") + part; };
				if (p.maxDeaths && r.hasDeaths && deaths > *p.maxDeaths)
					add(std::format("deaths {} over {}", deaths, *p.maxDeaths));
				if (p.maxTimeS && total > *p.maxTimeS)
					add(std::format("time {} over {}", ClockText(total), ClockText(*p.maxTimeS)));
				if (p.minLevel && reached < *p.minLevel)
					add(std::format("level {} under {}", reached, *p.minLevel));
				break;
			}

			const std::string label = r.imported ? r.importLabel : AirRollLabel(air.air, air.left, air.right, airRollConstantPct);
			const Motion& motion = r.hasEndMotion ? r.endMotion : r.levelsMotion;
			text += std::format("{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}\r\n",
				r.id, r.date, r.start, CsvField(r.map), CsvField(r.mode), reached > 0 ? std::to_string(reached) : std::string(),
				r.completed ? 1 : 0, Seconds3(total), r.hasDeaths ? std::to_string(deaths) : std::string(),
				Pct(air.left, air.air), Pct(air.right, air.air), CsvField(label),
				exclusion.empty() ? 0 : 1, CsvField(exclusion),
				r.timeSource, CsvField(reason), ClockText(total), CsvField(r.notes),
				MotionFields(motion, false, r.endKmh));

			// Gold splits: the best time on each level in any run that is not excluded.
			if (exclusion.empty())
				for (const auto& [level, time] : r.levelTimes)
				{
					if (level < 1 || time <= 0.0)
						continue;
					std::vector<double>& gold = newGolds[r.map];
					if (gold.size() < static_cast<size_t>(level))
						gold.resize(static_cast<size_t>(level), -1.0);
					double& best = gold[static_cast<size_t>(level - 1)];
					auto& goldRun = newGoldRuns[r.map];
					if (goldRun.size() < gold.size())
						goldRun.resize(gold.size());
					if (best < 0.0 || time < best)
					{
						best = time;
						goldRun[static_cast<size_t>(level - 1)].clear();
					}
					if (time == best) goldRun[static_cast<size_t>(level - 1)].insert(id);
				}

			if (r.completed && exclusion.empty() && total > 0.0)
			{
				eligible.insert(id);
				Pb pb;
				pb.runId = id;
				pb.total = total;
				const int last = r.levelCumulative.empty() ? 0 : r.levelCumulative.rbegin()->first;
				pb.cumulative.assign(static_cast<size_t>(std::max(0, last)), -1.0);
				pb.levelTimes.assign(static_cast<size_t>(std::max(0, last)), -1.0);
				for (const auto& [level, cumulative] : r.levelCumulative)
					if (level >= 1)
						pb.cumulative[static_cast<size_t>(level - 1)] = cumulative;
				for (const auto& [level, time] : r.levelTimes)
					if (level >= 1 && level <= last)
						pb.levelTimes[static_cast<size_t>(level - 1)] = time;
				const auto best = newPbs.find(r.map);
				if (best == newPbs.end() || total < best->second.total)
					newPbs[r.map] = pb;
				const auto bestSplits = newSplitPbs.find(r.map);
				if (!pb.cumulative.empty() && (bestSplits == newSplitPbs.end() || total < bestSplits->second.total))
					newSplitPbs[r.map] = std::move(pb);
			}
		}
		std::map<std::string, std::set<std::string>> keepRuns;
		for (const auto& [map, pb] : newPbs)
			keepRuns[map].insert(pb.runId);
		for (const auto& [map, pb] : newSplitPbs)
			keepRuns[map].insert(pb.runId);
		for (const auto& [map, ids] : newGoldRuns)
			for (const auto& ties : ids)
				keepRuns[map].insert(ties.begin(), ties.end());

		return { std::move(text), std::move(eligible), std::move(newPbs), std::move(newSplitPbs),
			std::move(newGolds), std::move(keepRuns), {} };
	}

	void RunTracker::PublishHistory(HistoryResult&& result)
	{
		if (result.eligible != eligibleGhosts)
		{
			eligibleGhosts = std::move(result.eligible);
			++ghostRevision;
		}
		pbs = std::move(result.pbs);
		splitPbs = std::move(result.splitPbs);
		golds = std::move(result.golds);
		keepRuns = std::move(result.keepRuns);
		csv::Publish(csvFolder / kRunsFile, result.text, true);
		runsDirty = false;
	}

	OverlayInfo RunTracker::GetOverlayInfo() const
	{
		OverlayInfo info;
		if (!enabled || refreshMap || !sequenceAddress || sequenceAddress == blockedAddress)
			return info;
		info.mapLoaded = true;
		info.map = mapName;
		info.running = running;
		info.resetNeedsReload = !running && manualReset;
		info.level = lastLevel;
		info.deaths = running ? lastDeaths : 0;
		const double sampleWorld = running ? WorldSeconds() : 0.0;
		info.runTime = running ? std::max(0.0, sampleWorld - runStartWorld) : lastRunTime;
		if (const auto pb = pbs.find(mapName); pb != pbs.end())
		{
			info.hasPb = true;
			info.pbTime = pb->second.total;
		}
		if (const auto ref = splitPbs.find(mapName); ref != splitPbs.end())
		{
			info.hasSplitRef = true;
			info.splitRefTime = ref->second.total;
			info.splitRefIsPb = info.hasPb && pbs.find(mapName)->second.runId == ref->second.runId;
		}
		const SplitChoice live = Splits(running ? lastLevel : 0);
		info.levelVsGold = live.levelVsGold;
		info.vsGhost = live.vsGhost;
		info.ghostFallback = live.ghostFallback;
		if (live.vsGhost)
		{
			info.ghostTime = racedGhost->Duration();
			info.ghostCompleted = racedGhost->completed;
		}
		if (running)
		{
			info.levelTime = std::max(0.0, sampleWorld - levelStartWorld);
			info.hasLevelRef = live.hasLevel;
			info.levelRef = live.level;
			info.hasTotalRef = live.hasTotal;
			info.totalRef = live.total;
		}
		info.clearedLevel = clearedLevel;
		info.clearedAgeS = clearedLevel > 0 ? RealSeconds() - clearedAtS : 0.0;
		if (info.clearedAgeS > kClearedShowS)
			info.clearedLevel = 0; // shown for a few seconds only
		if (info.clearedLevel > 0)
		{
			info.levelVsGold = clearedChoice.levelVsGold;
			info.vsGhost = clearedChoice.vsGhost;
			info.ghostFallback = clearedChoice.ghostFallback;
			info.ghostTime = clearedGhostTime;
			info.ghostCompleted = clearedGhostCompleted;
			info.hasSplitRef = !clearedRefId.empty();
			info.splitRefTime = clearedRefTime;
			info.splitRefIsPb = info.hasPb && pbs.find(mapName)->second.runId == clearedRefId;
		}
		info.clearedLevelTime = clearedLevelTime;
		info.clearedTotal = clearedTotal;
		info.hasClearedLevelSplit = hasClearedLevelSplit;
		info.clearedLevelDelta = clearedLevelDelta;
		info.hasClearedTotalSplit = hasClearedTotalSplit;
		info.clearedTotalDelta = clearedTotalDelta;
		return info;
	}

	SplitChoice RunTracker::Splits(int level) const
	{
		return Splits(level, splitCompare);
	}

	// The references for one level on this map: the PB run's, gold, or the ghost's.
	SplitChoice RunTracker::Splits(int level, SplitCompare mode) const
	{
		const auto pb = splitPbs.find(mapName);
		const auto gold = golds.find(mapName);
		const bool ghostHere = ghostComparisonEnabled && racedGhost && !mapName.empty() && ghostMap == mapName;
		return ChooseSplits(mode, level, pb != splitPbs.end() ? &pb->second : nullptr,
			gold != golds.end() ? &gold->second : nullptr, ghostHere ? &*racedGhost : nullptr);
	}
}
