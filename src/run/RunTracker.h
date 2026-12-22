#pragma once
#include "RunTransitions.h"

#include "bakkesmod/plugin/bakkesmodplugin.h"
#include "run/Fingerprint.h"
#include "run/CsvStore.h"
#include "run/MapProfiles.h"
#include "run/SplitRefs.h"
#include "record/RunRecorder.h"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace rings
{
	// Speed Rings 3 has no readable running timer. Use advancing world time
	// to identify frames, but sum their unrounded game deltas in double precision.
	struct FrameClock
	{
		float lastWorld = 0.f;
		double seconds = 0.0;
		double pendingPause = 0.0;
		double scoredPause = 0.0;

		void Advance(float world, float delta)
		{
			if (world <= lastWorld)
				return;
			// Speed Rings 3 freezes the display, then catches up on resume.
			seconds += pendingPause;
			scoredPause += pendingPause;
			pendingPause = 0.0;
			const double step = static_cast<double>(world) - lastWorld;
			// A missed callback must not discard the intervening game time.
			if (delta > 0.f && std::abs(step - delta) <= 0.001)
				seconds += delta;
			else
				seconds += step;
			lastWorld = world;
		}
	};

	// Follows a run on a map that has a profile in map_profiles.json, through the
	// map's own Kismet variables and, where the map has no death counter or timer
	// start, the car itself.
	//
	// levels.csv   append only, one line per level cleared, saved at once.
	// run_ends.csv append only, one line per run that ended while the game was running
	//              (completed, reload, timer stopped). Runs with no line here ended with the game.
	// runs.csv     one row per run, rebuilt from the two files above after every level
	//              and every run end, written to a temp file and then renamed.
	// What the overlay shows, read once per drawn frame.
	struct OverlayInfo
	{
		bool mapLoaded = false;   // a map with a profile is loaded
		std::string map;
		bool running = false;
		bool resetNeedsReload = false;
		int level = 0;
		int deaths = 0;
		double runTime = 0.0;     // seconds, live while running, final after the run ends
		double levelTime = 0.0;   // seconds on the current level, live while running
		bool hasPb = false;
		double pbTime = 0.0;
		// Splits compare with the fastest run that has level times. That is the PB
		// unless the PB was imported (no level times).
		bool hasSplitRef = false;
		double splitRefTime = 0.0;
		bool splitRefIsPb = true;
		bool levelVsGold = false; // level splits compare with gold splits, not the PB run
		// Both splits compare with the ghost being raced (setting "the ghost being raced").
		bool vsGhost = false;
		bool ghostFallback = false; // ghost chosen but none loaded, so the PB run is used
		double ghostTime = 0.0;     // the ghost run's time, for the label
		bool ghostCompleted = false;

		// References for the level being played, for the live splits.
		bool hasLevelRef = false;
		double levelRef = 0.0;    // PB run's (gold, ghost) time on this level
		bool hasTotalRef = false;
		double totalRef = 0.0;    // PB run's (ghost) cumulative time at the end of this level

		// The last level cleared in this run, shown for a few seconds after it is cleared.
		int clearedLevel = 0;     // 0 for none
		double clearedAgeS = 0.0; // real seconds since it was cleared
		double clearedLevelTime = 0.0;
		double clearedTotal = 0.0;
		bool hasClearedLevelSplit = false;
		double clearedLevelDelta = 0.0; // level time minus the reference's
		bool hasClearedTotalSplit = false;
		double clearedTotalDelta = 0.0; // cumulative time minus the PB run's at that level
	};

	class RunTracker
	{
	public:
		OverlayInfo GetOverlayInfo() const;
		explicit RunTracker(std::shared_ptr<GameWrapper> gameWrapper);

		void SetEnabled(bool value);
		bool IsEnabled() const { return enabled; }
		void BeginCapture(const std::filesystem::path& folder, const std::filesystem::path& journalPath);
		bool InitializeCsv(const std::filesystem::path& folder);
		bool SetCsvFolder(std::filesystem::path folder);
		std::optional<std::filesystem::path> TakeRejectedFolderFallback()
		{
			return std::exchange(rejectedFolderFallback, std::nullopt);
		}
		void SetMapLabelSource(std::function<std::string()> source) { mapLabelSource = std::move(source); }
		// Ends any run in progress and looks the loaded map up again in the new profiles.
		void SetProfiles(std::vector<MapProfile> value);
		void TrustProfiles(bool value, const std::filesystem::path& path = {});
		bool ProfilesCurrent();
		// Changes one map's thresholds without ending a run in progress.
		void SetThresholds(const std::string& mapName, std::optional<int> maxDeaths, std::optional<double> maxTimeS, std::optional<int> minLevel);

		// Called on every rendered frame (game thread).
		void OnFrame();
		// Called once per physics tick for every car (game thread). input may be null.
		void OnPhysicsTick(CarWrapper car, const ControllerInput* input);
		// Percent of airborne time one air roll direction must reach for the "Constant" label.
		void SetAirRollConstantPct(float value);
		// What the splits compare with: the PB run, gold splits for the level split
		// (best time on each level in any run that is not excluded), or the ghost being raced.
		void SetSplitCompare(SplitCompare value) { splitCompare = value; }
		// Keep the reference while the actor is hidden or has finished its run.
		void EnableGhostComparison(bool value) { ghostComparisonEnabled = value; }
		void SetRacedGhost(const std::string& map, LevelTimes times) { ghostMap = map; racedGhost = std::move(times); }
		void ClearRacedGhost() { ghostMap.clear(); racedGhost.reset(); }
		// Only while bound to a recognised map with logging active.
		std::uint64_t PlaybackBinding() const { return enabled && OnRingsMap() ? bindingId : 0; }
		std::uint64_t RunGeneration() const { return runGeneration; }
		const std::string& PlaybackMap() const { return mapName; }
		int PlaybackLevel() const { return lastLevel; }
		const Fingerprint& PlaybackFingerprint() const { return lastFingerprint; }
		const std::set<std::string>& EligibleRecordings() const { return eligibleGhosts; }
		bool EligibleGhost(const std::string& id) const { return eligibleGhosts.contains(id); }
		std::uint64_t GhostRevision() const { return ghostRevision; }
		std::optional<float> StartGateY() const { return OnRingsMap() ? profile.startGateY : std::nullopt; }
		bool Running() const { return running; }
		// Goes up by one each time a run is completed (map finished).
		std::uint64_t FinishedRuns() const { return finishedRuns; }
		// A fresh binding even if the map loader reuses a sequence address.
		std::uint64_t SpeedTimerBinding() const
		{
			return PlaybackBinding() && useFrameClock && profile.start == "takeoff"
				&& profile.startGateY == kSpeedRingsStartY && profile.finalLevel == 14
				? bindingId : 0;
		}
		std::uintptr_t SpeedSequence() const { return SpeedTimerBinding() ? sequenceAddress : 0; }
		void OnSpeedTimerTouch(bool start);
		void QueueSpeedTouch(bool start)
		{
			touchBinding = SpeedTimerBinding();
			(start ? startTouch : finishTouch) = true;
		}
		bool OnRingsMap() const { return !refreshMap && sequenceAddress && varLevel; }
		// Maps with a Timing variable (Lethamyr) only respawn the car once their timer runs.
		bool HasTimingVar() const { return varTiming != 0; }
		bool MapTimerRunning() const { return OnRingsMap() && ReadBool(varTiming); }
		double RunTimeNow() const { return running ? std::max(0.0, static_cast<double>(WorldSeconds() - runStartWorld)) : 0.0; }
		// Every run is also recorded to a run file through this (null: not recorded).
		void SetRecorder(RunRecorder* value) { recorder = value; }
		// Called from map unload events: the map's Kismet objects must not be read after this.
		void OnMapUnload();
		void OnTrainingReset();
		void OnMapLoaded() { blockedAddress = 0; refreshMap = true; }
		// Called when the plugin unloads (game closing or plugin reload).
		void OnPluginUnload();
		bool RebuildRuns(std::set<std::string>* retentionCandidates = nullptr);

	private:
		void CsvError(const std::string& message);
		bool BuildHistory(std::set<std::string>* retentionCandidates);
		enum class VarType { Int, Bool, Any };
		// Seconds in the air, and of those, with air roll left or right held.
		struct AirRoll
		{
			double air = 0.0;
			double left = 0.0;
			double right = 0.0;
		};
		// Speed and boost over active time: seconds, except distance in units.
		// Active time leaves out paused time, the respawn tick, frozen frames and the
		// car standing still after a respawn, so deaths do not drag the average down.
		// Every surface counts, only airborne is limited to time with no wheel down.
		struct Motion
		{
			double active = 0.0;
			double supersonic = 0.0;
			double boostHeld = 0.0;
			double boostActive = 0.0;
			double distance = 0.0;
			double airborne = 0.0;
		};


		bool Attach();
		void Drop(const std::string& reason);
		std::uintptr_t FindVar(SequenceWrapper& main, const std::string& name, VarType type);
		int ReadInt(std::uintptr_t address) const;
		bool ReadBool(std::uintptr_t address) const;
		std::string ReadText(std::uintptr_t address) const;
		bool FinishSignal();
		void SampleFrame();
		void SampleTimer(double world);
		TimerReading timerReading;
		std::vector<std::string> clockTrace;
		double retryBindingAt = 0;
		std::uint64_t touchBinding = 0;
		bool startTouch = false, finishTouch = false;
		int CurrentDeaths() const;
		double WorldSeconds(double* scoredPause = nullptr) const;
		void AdvanceFrameClock();
		double RealSeconds() const;
		std::string ReadMode() const;

		void StartRun(double worldNow, bool triggerStart = false);
		void LevelCleared(int level, double worldNow, int deathsNow, bool endingRun = false);
		// Uses only values already read, so it is safe while the map is unloading.
		void EndRun(const std::string& reason, bool completed, int levelsReached, double worldNow, int deathsNow);
		void Queue(const std::string& file, const std::string& line);
		void FlushPending();
		std::filesystem::path journal, primaryJournal, startupJournal, startupFolder;
		bool startupLoaded = false;
		void LoadStartupRows();
		bool journalDirty = false;

		std::shared_ptr<GameWrapper> gameWrapper;
		std::function<std::string()> mapLabelSource;
		std::filesystem::path csvFolder;
		std::optional<std::filesystem::path> deferredCsvFolder, rejectedFolderFallback;
		bool enabled = false;
		std::vector<MapProfile> profiles;
		std::filesystem::path profilePath;
		std::string profileStamp;

		// Map being followed. 0 when no map with a profile is loaded.
		std::uintptr_t sequenceAddress = 0;
		bool refreshMap = false;
		std::uintptr_t blockedAddress = 0; // main sequence of a map that is unloading
		std::uintptr_t checkedAddress = 0; // last main sequence that turned out to have no profile
		Fingerprint lastFingerprint;       // of the last map checked
		MapProfile profile;
		std::string mapName;  // profile name, written to the CSV files
		std::string mapLabel; // label the map was found by (state file or engine name)
		std::uintptr_t varTiming = 0, varLevel = 0, varDeaths = 0, varSeconds = 0, varMinutes = 0;
		std::vector<std::pair<std::string, std::uintptr_t>> modeVars;
		std::vector<std::uintptr_t> finishVars;
		std::vector<std::string> finishValues;

		// Values seen on the previous frame.
		bool lastTiming = false;
		bool manualReset = false;
		bool checkpointReset = false;
		int lastLevel = 0;
		int lastDeaths = 0;
		double lastWorld = 0.0;

		// The car, for maps that start on takeoff or count deaths by teleport.
		std::uintptr_t carAddress = 0;
		bool hasLastLocation = false;
		Vector lastLocation;
		double lastTickWorld = 0.0;
		double lastTickPause = 0.0;
		bool lastOnGround = false;
		bool armed = false;      // the next level 1 start event begins a fresh attempt
		int teleportDeaths = 0;  // deaths in the current run, teleport maps

		// Current run.
		bool running = false;
		std::string runId;
		std::string runDate;
		std::string runStartTime;
		std::string runMode;
		double runStartWorld = 0.0;
		FrameClock frameClock;
		double viewportSteady = 0.0;
		std::uint64_t bindingId = 0;
		bool useFrameClock = false; // Speed trigger and pause catch-up
		bool accumulateWorld = false; // Neon game deltas, excluding pauses
		double levelStartWorld = 0.0;
		int deathsAtLevelStart = 0;
		int levelsWritten = 0;
		AirRoll levelAir;
		AirRoll runAir;
		float airRollConstantPct = 80.f;
		Motion levelMotion;
		Motion runMotion;
		GhostFrame motionPrevious;
		bool settling = false; // after a respawn, until the car moves again

		// PB per map: the fastest completed run that is not excluded, with its
		// cumulative time and level time at each level (index 0 is level 1, -1 when
		// missing). Worked out in RebuildRuns.
		using Pb = LevelTimes;
		struct HistoryInput
		{
			std::filesystem::path csvFolder;
			std::vector<MapProfile> profiles;
			std::string mapName, runId, runDate, runStartTime, runMode, clock;
			float airRollConstantPct;
			bool running;
		};
		struct HistoryResult
		{
			std::string text;
			std::set<std::string> eligible;
			std::map<std::string, Pb> pbs, splitPbs;
			std::map<std::string, std::vector<double>> golds;
			std::map<std::string, std::set<std::string>> keepRuns;
			std::vector<std::string> stamps;
		};
		HistoryInput HistorySnapshot() const;
		static HistoryResult CalculateHistory(const HistoryInput&, std::set<std::string>*);
		void PublishHistory(HistoryResult&&);
		void PollHistory();
		void ScheduleHistory();
		std::future<HistoryResult> historyTask;
		std::uint64_t historyGeneration = 0, historySubmitted = 0;
		bool historyRequested = false;
		std::set<std::string> eligibleGhosts;
		std::uint64_t ghostRevision = 0;
		std::map<std::string, Pb> pbs;      // imported runs included, may have no level times
		std::map<std::string, Pb> splitPbs; // fastest run with level times, used for splits
		// Gold splits per map: best time on each level in any logged run that is not excluded.
		std::map<std::string, std::vector<double>> golds;
		// Per map, the runs whose files are always kept: the PB and the runs holding gold splits.
		std::map<std::string, std::set<std::string>> keepRuns;
		RunRecorder* recorder = nullptr;
		SplitCompare splitCompare = SplitCompare::PbRun;
		std::string ghostMap;
		std::optional<LevelTimes> racedGhost;
		bool ghostComparisonEnabled = true;
		std::uint64_t runGeneration = 0;
		// The references for one level under the current setting.
		SplitChoice Splits(int level) const;
		SplitChoice Splits(int level, SplitCompare mode) const;
		// The last level cleared, with its splits against the references as they were
		// at that moment (before this run could become the PB or set a gold).
		int clearedLevel = 0;
		double clearedAtS = 0.0;
		double clearedLevelTime = 0.0;
		double clearedTotal = 0.0;
		bool hasClearedLevelSplit = false;
		double clearedLevelDelta = 0.0;
		bool hasClearedTotalSplit = false;
		double clearedTotalDelta = 0.0;
		SplitChoice clearedChoice;
		double clearedGhostTime = 0.0;
		bool clearedGhostCompleted = false;
		std::string clearedRefId;
		double clearedRefTime = 0.0;
		double lastRunTime = 0.0; // shown after a run ends
		std::uint64_t finishedRuns = 0;

		// Lines not yet written (for example while Excel has the file open).
		std::vector<csv::Pending> pending;
		bool runsDirty = false;
		double nextRetryS = 0.0;
		std::string lastError;
	};
}
