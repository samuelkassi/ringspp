#pragma once

#include "bakkesmod/plugin/bakkesmodplugin.h"
#include "record/GhostFile.h"
#include "library/GhostShare.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace rings
{
	// Records every run to a .rlghost file under <data>/ringspp/maps/<map-id>/runs/.
	// The game thread only collects frames and hands them over. Encoding,
	// compression and every file write happen on the recorder's own thread, so
	// recording never holds up a frame.
	class RunRecorder
	{
	public:
		RunRecorder(std::shared_ptr<GameWrapper> gameWrapper, std::filesystem::path root, std::string pluginVersion);
		~RunRecorder(); // finishes queued writes

		// Settings, bound to cvars.
		std::shared_ptr<bool> enabled = std::make_shared<bool>(true);
		std::shared_ptr<std::string> playerName = std::make_shared<std::string>();
		std::shared_ptr<int> keepMode = std::make_shared<int>(0);   // 0 all, 1 PB and gold plus the last N, 2 PB and gold only
		std::shared_ptr<int> keepLast = std::make_shared<int>(20);

		// Game thread. `run` holds the map, run id and the other header fields known
		// to RunTracker. The loadout and player name are added here.
		void Begin(nlohmann::json run, CarWrapper car);
		void AddFrame(const GhostFrame& frame);
		void LevelCleared(nlohmann::json level);
		void Death(int level);
		void CancelLastDeath(); // teleport maps: the respawn at the finish was not a death
		// `result`: end_reason, completed, levels_reached, total_time, deaths. `keep`:
		// run ids retention must never delete (PB and the runs holding gold splits).
		void InvalidateRetention();
		static std::vector<std::string> HistoryStamps(const std::filesystem::path& folder);
		void SetRetentionCandidates(std::set<std::string> ids) { retentionCandidates = std::move(ids); }
		void SetEligibleRecordings(std::set<std::string> ids) { eligibleRecordings = std::move(ids); }
		void End(nlohmann::json result, std::set<std::string> keep, bool allowRetention, std::filesystem::path history = {}, std::vector<std::string> stamps = {});
		bool Recording() const { return recording; }
		std::uint32_t FrameCount() const { return frameCount; }

		// Game thread: logs what the writer thread reported.
		struct GhostTarget
		{
			std::string map;
			library::GhostKey key;
			std::string stamp;
		};
		bool Poll(std::vector<GhostTarget>& deleted, const std::string& currentMap); // true when the picker should rescan the current map

		// Sharing is serialized with recovery, retention and index writes.
		enum class ShareAction { Inbox, Import, Export, Rename, Remove };
		void Share(ShareAction action, std::filesystem::path path = {},
			GhostTarget target = {}, std::string displayName = {});
		struct ShareState { bool busy = false; std::string message; bool missedRequest = false; };
		ShareState Sharing() const { std::lock_guard lock(reportMutex); return sharing; }

		// Finds a run file: "last" (or empty) for the newest, else part of a run id or file name.
		std::filesystem::path Find(const std::string& query) const;
		std::filesystem::path Root() const { return root; }
		static std::string MapId(const std::string& mapName);

	private:
		struct Job
		{
			enum class Kind { Open, Bytes, Chunk, Finish, Recover, Share, Stop } kind;
			std::filesystem::path path;
			std::vector<std::uint8_t> bytes;
			std::vector<GhostFrame> frames;
			std::uint32_t firstFrame = 0;
			nlohmann::json result;
			std::set<std::string> keep;
			std::optional<std::set<std::string>> candidates;
			std::set<std::string> eligible;
			std::uint64_t generation = 0;
			std::filesystem::path history;
			std::vector<std::string> historyStamps;
			int keepMode = 0;
			int keepLast = 0;
			ShareAction action = ShareAction::Inbox;
			GhostTarget target;
			std::string displayName;
		};
		void Push(Job job);
		void FlushFrames();
		void WriterLoop();
		void ProcessJob(Job& job);
		void ProcessShare(const Job& job);
		void Report(std::string message);
		// Writer thread.
		bool Finalize(const std::filesystem::path& part, nlohmann::json result, std::string expected = {});
		void RecoverParts(const std::filesystem::path& skip);
		void ApplyRetention(const std::filesystem::path& runsFolder, const Job& job);
		void RebuildIndex(const std::filesystem::path& mapFolder);
		void WriteIndex(const std::filesystem::path& mapFolder);
		void RecoverOne(const std::filesystem::path& path, bool& any);
		std::set<std::filesystem::path> indexRetries; // writer thread only
		std::chrono::steady_clock::time_point retryIndexAt{};
		nlohmann::json CaptureLoadout(CarWrapper car);

		std::shared_ptr<GameWrapper> gameWrapper;
		std::filesystem::path root;
		std::string pluginVersion;

		// Game thread state.
		bool recording = false;
		std::optional<std::set<std::string>> retentionCandidates;
		std::set<std::string> eligibleRecordings;
		std::filesystem::path partPath;
		std::vector<GhostFrame> pending;
		std::uint32_t frameCount = 0;
		std::uint32_t chunkStart = 0;
		int deaths = 0;
		double lastFrameTime = -1.0;

		// Writer thread.
		std::atomic_bool stopping{ false };
		std::mutex retentionMutex;
		std::atomic_uint64_t generation{ 0 };
		std::mutex mutex;
		std::condition_variable wake;
		std::deque<Job> jobs;
		std::thread writer;
		std::ofstream out;
		std::filesystem::path openPart; // the .part being written, skipped by recovery

		mutable std::mutex reportMutex;
		ShareState sharing;
		std::vector<GhostTarget> deletedGhosts;
		bool refreshPicker = false;
		std::set<std::string> publishedMaps;
		std::vector<std::string> reports;
	};
}
