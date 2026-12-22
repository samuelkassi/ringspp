#pragma once
#include "library/GhostManage.h"
#include "ghost/GhostGuides.h"
#include "ghost/GhostTimeline.h"
#include "run/MapProfiles.h"
#include "run/SplitRefs.h"
#include <map>
#include <set>
#include <memory>

namespace rings::playback
{
	using Key = library::GhostKey;
	struct Choice
	{
		Key id;
		std::string label, customName;
		std::filesystem::path file;
		std::string stamp, rowId;
	};

	// ImGui restarts string hashing at ###. Encode each field so delimiters
	// and arbitrary player names cannot change where the identity starts.
	inline std::string RowId(const std::string& map, const Key& key, const std::string& stamp, bool automatic)
	{
		std::string result = automatic ? "pb" : "run";
		constexpr char hex[] = "0123456789abcdef";
		for (const auto* part : { &map, &key.player, &key.runId, &stamp })
		{
			result += '/';
			for (unsigned char c : *part)
			{
				result += hex[c >> 4];
				result += hex[c & 15];
			}
		}
		return result;
	}
	struct Recording { std::filesystem::path path; bool imported; std::string stamp; };
	struct Request
	{
		std::filesystem::path folder;
		std::string map;
		int variables, objects;
		std::optional<float> gate;
		std::set<std::string> eligible;
		Key selected, verified;
		std::string verifiedStamp;
		bool prepare;
	};
	struct Prepared
	{
		Key id;
		GhostRun run;
		std::vector<size_t> deaths;
		LevelTimes splits;
		double offset = 0;
	};
	struct Catalogue
	{
		std::map<Key, Recording> paths;
		library::GhostNames names;
		Key pb;
		std::shared_ptr<const std::vector<Choice>> choices;
		std::optional<Prepared> prepared;
	};

	inline bool Decode(const Request& q, const Key& id, const Recording& file, GhostRun& run)
	{
		if (library::FileStamp(file.path) != file.stamp) return false;
		run = ReadGhostFile(file.path, true);
		return library::Playable(run, q.map, id) && library::FileStamp(file.path) == file.stamp &&
			(!file.imported || library::CompareMap(run.header, q.variables, q.objects, {}) != library::MapMatch::Different);
	}

	inline void Index(Prepared& data, const Request& q, const Recording& file)
	{
		const auto& run = data.run;
		const auto& id = data.id;
		data.deaths = GhostDeathFrames(run);
		// Older Speed Rings runs include the approach from takeoff to the timer.
		// Trigger-timed recordings can begin just before the old ramp gate.
		double& playbackOffset = data.offset;
		if (const auto gate = q.gate; gate && !run.header.value("speed_trigger_start", false)
			&& !run.header.value("speed_ramp_start", false)
			&& run.header.value("map", "") == "Speed Rings 3" && run.frames.front().location[1] > *gate)
		{
			for (size_t i = 1; i < run.frames.size() && run.frames[i].time < 2.0; ++i)
			{
				const auto& a = run.frames[i - 1];
				const auto& b = run.frames[i];
				if (auto fraction = StartCrossing(a.location[1], b.location[1], *gate))
				{
					playbackOffset = a.time + *fraction * (b.time - a.time);
					break;
				}
			}
		}
		if (!file.imported)
			data.splits = GhostLevelTimes(id.runId, run.levels, run.header.at("result"), playbackOffset);
	}

	// Value-only input. No live tracker, engine, writer or picker references.
	inline Catalogue Scan(const Request& q)
	{
		Catalogue out;
		const auto& folder = q.folder;
		const auto& map = q.map;
		auto& paths = out.paths;
		auto& pb = out.pb;
		auto& names = out.names;
		names = library::GhostNames::Load(folder);
		std::vector<Choice> choices;
		std::vector<library::PbCandidate> candidates;
		// Own files win if a copy was also placed in imported by hand.
		for (const bool shared : { false, true })
		{
			const auto dir = folder / (shared ? "imported" : "runs");
			std::error_code ec;
			using Iterator = std::filesystem::recursive_directory_iterator;
			for (Iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ec), end;
				!ec && it != end; it.increment(ec))
			{
				if (!shared) it.disable_recursion_pending();
				const auto& path = it->path();
				if (path.extension() != ".rlghost" || !it->is_regular_file(ec))
					continue;
				try
				{
					const auto stamp = library::FileStamp(path);
					if (stamp.empty()) continue;
					const auto h = ReadGhostHeader(path);
					if (library::FileStamp(path) != stamp) continue;
					if (!h.is_object() || h.value("map", "") != map) continue;
					const auto id = library::KeyOf(h);
					if (id.empty() || paths.contains(id)) continue;
					const auto match = library::CompareMap(h, q.variables, q.objects, {});
					if (shared && match == library::MapMatch::Different) continue;
					const auto& result = h.at("result");
					const double time = result.value("total_time", 0.0);
					if (!std::isfinite(time) || time < 0 || time > 86400 || result.value("frames", 0) <= 0)
						continue;
					const bool finished = result.value("completed", false);
					auto label = std::format("{}{}  {}  {}  {}  {} deaths", shared ? "[Imported] " : "",
						h.value("date", ""), h.value("start_time", ""), names.Label(id, id.player.empty() ? "Unknown player" : id.player),
						GhostTime(time), result.value("deaths", 0));
					if (!finished)
						label += std::format("  (partial, L{})", result.value("levels_reached", 0));
					if (match == library::MapMatch::Updated) label += "  (map version differs)";
					candidates.push_back({ id.runId, time, finished, shared });
					choices.push_back({ id, std::move(label), names.Label(id, ""), path, stamp });
					paths.emplace(id, Recording{ path, shared, stamp });
				}
				catch (const nlohmann::json::exception&) { continue; }
			}
		}
		std::sort(choices.begin(), choices.end(), [](const Choice& a, const Choice& b) {
			return a.id.runId != b.id.runId ? a.id.runId > b.id.runId : a.id.player < b.id.player;
		});
		// Reuse the winning decode for playback. A catalogue-only refresh
		// can trust the previous winner while stamp and eligibility still match.
		std::set<std::string> invalid;
		for (;;)
		{
			const auto bestId = library::PickPb(candidates, [&](const std::string& id) {
				return !invalid.contains(id) && q.eligible.contains(id);
			});
			if (bestId.empty()) break;
			for (const auto& [key, file] : paths)
			{
				if (key.runId != bestId || file.imported) continue;
				const bool want = q.prepare && (q.selected.empty() || q.selected == key);
				try
				{
					if (want || key != q.verified || file.stamp != q.verifiedStamp)
					{
						Prepared data{ key };
						if (!Decode(q, key, file, data.run)) continue;
						if (want) out.prepared = std::move(data);
					}
					pb = key;
					break;
				}
				catch (const std::exception&) { continue; }
			}
			if (!pb.empty()) break;
			invalid.insert(bestId);
		}
		Choice best{ {}, "PB (no eligible recording)" };
		for (const auto& choice : choices)
		{
			if (choice.id != pb) continue;
			best = choice;
			best.id = {}; // the PB row follows future PBs
			best.label = "PB  " + choice.label;
			break;
		}
		best.rowId = RowId(map, pb, best.stamp, true);
		for (auto& choice : choices)
			choice.rowId = RowId(map, choice.id, choice.stamp, false);
		choices.insert(choices.begin(), std::move(best));
		out.choices = std::make_shared<const std::vector<Choice>>(std::move(choices));
		const auto& id = q.selected.empty() ? pb : q.selected;
		if (q.prepare && paths.contains(id))
		{
			const auto& file = paths.at(id);
			try
			{
				if (!out.prepared)
				{
					Prepared data{ id };
					if (!Decode(q, id, file, data.run)) return out;
					out.prepared = std::move(data);
				}
				Index(*out.prepared, q, file);
			}
			catch (const std::exception&) { out.prepared.reset(); }
		}
		return out;
	}
}
