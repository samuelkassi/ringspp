#pragma once

#include "bakkesmod/plugin/bakkesmodplugin.h"
#include "record/RunRecorder.h"
#include "library/GhostManage.h"
#include "ghost/GhostSetup.h"
#include "ghost/PlaybackFiles.h"
#include <atomic>
#include <future>
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace rings
{
	class RunTracker;
	struct OverlayLayout;

	class GhostPlayback
	{
	public:
		GhostPlayback(std::shared_ptr<GameWrapper>, std::shared_ptr<CVarManagerWrapper>, RunRecorder*, RunTracker*);
		void OnFrame();
		void BeforeTrackerFrame();
		bool OnVehicleInput(CarWrapper car, void* params);
		void Draw(CanvasWrapper& canvas, const OverlayLayout& layout);
		void LeaveMap();
		void Stop();
		void OnReset();
		void AfterReset();

		using Key = library::GhostKey;
		using Choice = playback::Choice;
		struct Menu
		{
			std::string map, status;
			Key selected, best;
			// Share a read-only catalogue across render frames, even during a refresh.
			std::shared_ptr<const std::vector<Choice>> choices;
		};
		Menu Snapshot() const { pickerRequested = true; std::lock_guard lock(menuMutex); return menu; }

		void Select(const std::string& map, const Key& id, const std::string& stamp);
		void Export(const std::string& map, const Key& id, const std::string& stamp);
		void OnDeleted(const RunRecorder::GhostTarget& target);
		void Refresh() { ++generation; refreshAt = 0; prepared.reset(); }
		static constexpr const char* boosts[] = {
			"Crimson", "Lime", "Black", "Sky Blue", "Cobalt", "Burnt Sienna", "Forest Green",
			"Purple", "Pink", "Orange", "Grey", "Titanium White", "Saffron", "Gold", "Dev Boost", "Gold Rush"
		};

	private:
		void ArmSpeedTimer();
		void WatchSpeedTimer();
		struct SpeedProbe
		{
			std::uintptr_t sequence = 0;
			int start = -1, finish = -1, countOffset = -1, timeOffset = -1;
			struct Touch { int count = 0; float time = 0; };
			Touch startTouch, endTouch;
			bool sampled = false;
		} speedProbe;
		std::uint64_t timerBinding = 0, binding = 0, departing = 0, revision = 0;
		std::shared_ptr<GameWrapper> gameWrapper;
		RunRecorder* recorder;
		RunTracker* tracker;

		mutable std::mutex menuMutex;
		Menu menu;
		std::map<std::string, Key> selections;
		std::map<Key, playback::Recording> paths;
		mutable std::atomic<bool> pickerRequested{ false };
		std::future<playback::Catalogue> scan;
		std::optional<playback::Prepared> prepared;
		std::uint64_t generation = 0, requestedGeneration = 0;
		bool previouslyOff = true, missingReported = false;
		Key pb, loaded, worldGhost;
		library::GhostNames names;
		bool queued = false;
		bool imported = false;
		std::string player, duration;
		struct TagPart { std::string text; float width = 0; }; // empty text draws a square
		std::vector<TagPart> tagParts;
		bool tagRomanized = false;
		float tagScale = 0, titleWidth = 0, titleHeight = 0;
		void LayoutTag(CanvasWrapper& canvas, float scale);
		std::uint64_t seenFinishes = 0;
		bool afterFinish = false; // a run was finished: no tag until the next run or a reset
		bool WantsBoost() const { return boosting && !hiddenNow && *boostTrail && *enabled; }
		bool boostRequested = false, boostReported = false;
		bool ShowTag() const { return *tag; }
		void Catalogue(bool off, double now);
		void Status(const std::string&);
		void Load(const Key&);
		void RetireRecording();
		ResetReplay replay;
		std::uintptr_t lastLocalCar = 0;
		void QueueReplay(const Key& id);
		bool OldGhostGone();
		bool SameRecording(const Key& id) const;
		void RemoveActor();
		std::uint64_t runGeneration = 0;
		double refreshAt = 0, retryAt = 0, resetUntil = 0, spawnDeadline = 0;
		double restoreAt = 0, collisionAt = 0, nextGap = 0;
		int restoreAttempts = 0, collisionPass = 0, activeBoost = 0;
		bool submittingLoadout = false;
		bool wasRunning = false, hiddenNow = true, boosting = false, waiting = false;
		std::optional<double> gap;
		GhostRun run;
		std::vector<size_t> deathFrames;
		GhostFrame displayedFrame;
		bool guidesLive = false; // displayedFrame was set by the latest tick of this run
		double ghostTime = 0, playbackOffset = 0;
		std::uintptr_t ghostAddress = 0;
		Vector tagPosition{ 0, 0, 0 };
		CarWrapper Ghost();
		void SpawnCar();
		void FindSpawnedCar();
		void PrepareLoadout(CarWrapper);
		void ApplyLoadout(CarWrapper);
		void SetVisible(CarWrapper, bool visible);
		bool suspended = false;
		bool waitForNextRun = false;
		Key retiredId;
		std::string referenceStamp;
		double timerRetryAt = 0;
		void CollisionOff(CarWrapper);
		CarWrapper OwnedCar();
		void DrainCancelledSpawn();
		std::string botName;
		std::uintptr_t spawnWorld = 0, controller = 0, playerEntry = 0;
		bool cleanupPending = false;
		Setup setup = Setup::AwaitController;
		const GhostFrame* FrameAt(double, GhostFrame&) const;
		bool ScanFlatObjects();
		int flatCursor = 0, flatLimit = 0;
		std::vector<int> flatCandidates;
		bool ApplyFlat();
		struct FlatState;
		bool SetFlatOpacity(float, FlatState&);
		struct FlatState
		{
			float applied = -1.f;
			int wheelIndex = -1, ownerOffset = -1, parameter = -1;
			std::uintptr_t instance = 0;
			std::array<float, 3> colour{};
		} flat;

		std::shared_ptr<bool> enabled = std::make_shared<bool>(false);
		std::shared_ptr<bool> romanize = std::make_shared<bool>(true);
		std::shared_ptr<bool> tag = std::make_shared<bool>(true);
		std::shared_ptr<bool> markers = std::make_shared<bool>(true);
		std::shared_ptr<bool> pathLine = std::make_shared<bool>(false);
		std::shared_ptr<bool> inputs = std::make_shared<bool>(false);
		std::shared_ptr<bool> boostTrail = std::make_shared<bool>(true);
		std::shared_ptr<int> boost = std::make_shared<int>(12);
		std::shared_ptr<float> opacity = std::make_shared<float>(40.f);
		std::shared_ptr<float> fadeDistance = std::make_shared<float>(500.f);
		std::shared_ptr<int> rgb = std::make_shared<int>(65535);
		std::array<float, 3> Colour() const;
	};
}
