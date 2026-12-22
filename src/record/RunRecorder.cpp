#include "pch.h"
#include "FileText.h"
#include "record/RunRecorder.h"
#include "run/CsvStore.h"
#include "library/GhostManage.h"

#include "bakkesmod/wrappers/includes.h"
#include "bakkesmod/wrappers/items/ItemsWrapper.h"
#include "bakkesmod/wrappers/items/LoadoutSaveWrapper.h"
#include "bakkesmod/wrappers/items/LoadoutSetWrapper.h"
#include "bakkesmod/wrappers/items/LoadoutWrapper.h"
#include "bakkesmod/wrappers/items/OnlineProductWrapper.h"
#include "bakkesmod/wrappers/items/attributes/ProductAttribute_PaintedWrapper.h"
#include "bakkesmod/wrappers/items/attributes/ProductAttribute_SpecialEditionWrapper.h"
#include "bakkesmod/wrappers/items/attributes/ProductAttribute_TeamEditionWrapper.h"

#include <algorithm>
#include <cctype>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#pragma comment(lib, "shell32.lib")

namespace rings
{
	namespace
	{
		std::string InstanceText(const ProductInstanceID& id)
		{
			return std::format("{:016x}{:016x}", id.upper_bits, id.lower_bits);
		}

		struct FileHandle
		{
			HANDLE value;
			~FileHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
		};
	}

	RunRecorder::RunRecorder(std::shared_ptr<GameWrapper> gameWrapper, std::filesystem::path root, std::string pluginVersion)
		: gameWrapper(std::move(gameWrapper)), root(std::move(root)), pluginVersion(std::move(pluginVersion))
	{
		writer = std::thread([this] { WriterLoop(); });
		// Runs cut off by a crash or a closed game are finished from their .part files.
		Push({ Job::Kind::Recover });
		Share(ShareAction::Inbox);
	}

	RunRecorder::~RunRecorder()
	{
		stopping = true;
		InvalidateRetention();
		{
			std::lock_guard lock(mutex);
			std::erase_if(jobs, [](const Job& j) { return j.kind == Job::Kind::Share; });
		}
		Push({ Job::Kind::Stop });
		if (writer.joinable())
			writer.join();
	}

	std::string RunRecorder::MapId(const std::string& mapName)
	{
		return library::MapIdFor(mapName);
	}

	// The loadout of the car the run is played with: every item with its paint and
	// edition, the team colours and the body, so a ghost can show it even after the
	// preset is changed or deleted.
	nlohmann::json RunRecorder::CaptureLoadout(CarWrapper car)
	{
		nlohmann::json loadout = nlohmann::json::object();
		if (car.IsNull())
			return loadout;
		const int team = car.GetLoadoutTeamIndex() == 1 ? 1 : 0;
		loadout["team"] = team;
		loadout["body"] = car.GetLoadoutBody();

		LoadoutSaveWrapper save = gameWrapper->GetUserLoadoutSave();
		if (!save)
			return loadout;
		LoadoutSetWrapper preset = save.GetEquippedLoadout();
		if (!preset)
			return loadout;
		loadout["preset"] = preset.GetName();
		const LoadoutSetData data = preset.GetLoadoutData();
		LoadoutWrapper l = team == 1 ? data.orange : data.blue;
		if (!l)
			return loadout;
		loadout["primary_paint"] = l.GetPrimaryPaintColorId();
		loadout["accent_paint"] = l.GetAccentPaintColorId();
		loadout["primary_finish"] = l.GetPrimaryFinishId();
		loadout["accent_finish"] = l.GetAccentFinishId();

		ArrayWrapper<int> products = l.GetLoadout();
		const std::vector<ProductInstanceID> online = l.GetOnlineLoadoutV2();
		ItemsWrapper items = gameWrapper->GetItemsWrapper();
		nlohmann::json list = nlohmann::json::array();
		std::map<std::string, std::uintptr_t> ownedProducts; // by instance id, filled only if needed
		const int count = products.Count();
		for (int slot = 0; slot < count; slot++)
		{
			const int product = products.Get(slot);
			const bool hasInstance = static_cast<size_t>(slot) < online.size()
				&& (online[slot].upper_bits != 0 || online[slot].lower_bits != 0);
			if (product == 0 && !hasInstance)
				continue;
			nlohmann::json item = { { "slot", slot }, { "product", product } };
			if (hasInstance)
			{
				item["instance"] = InstanceText(online[slot]);
				OnlineProductWrapper op = items ? items.GetOnlineProduct(online[slot]) : OnlineProductWrapper(0);
				item["found_by"] = op ? "instance" : "none";
				// In freeplay the lookup by instance can come back empty: then the
				// owned items list (read at most once per run start) has the same item.
				if (!op && items)
				{
					if (ownedProducts.empty())
					{
						ArrayWrapper<OnlineProductWrapper> owned = items.GetOwnedProducts();
						for (int i = 0; i < owned.Count(); i++)
						{
							OnlineProductWrapper o = owned.Get(i);
							if (o)
								ownedProducts[InstanceText(o.GetInstanceIDV2())] = o.memory_address;
						}
					}
					if (const auto found = ownedProducts.find(InstanceText(online[slot])); found != ownedProducts.end())
					{
						op = OnlineProductWrapper(found->second);
						item["found_by"] = "owned items";
					}
				}
				if (op)
				{
					item["product"] = op.GetProductID();
					// Each attribute's type is kept as the game names it, so a ghost can
					// still be matched up if a name here turns out not to be the game's.
					ArrayWrapper<ProductAttributeWrapper> attributes = op.GetAttributes();
					nlohmann::json kinds = nlohmann::json::array();
					for (int i = 0; i < attributes.Count(); i++)
					{
						ProductAttributeWrapper a = attributes.Get(i);
						if (a.IsNull())
							continue;
						const std::string type = a.GetAttributeType() + " " + a.GetTypename();
						kinds.push_back(type);
						if (type.find("Painted") != std::string::npos)
							item["paint"] = ProductAttribute_PaintedWrapper(a.memory_address).GetPaintID();
						else if (type.find("SpecialEdition") != std::string::npos)
							item["special_edition"] = ProductAttribute_SpecialEditionWrapper(a.memory_address).GetEditionID();
						else if (type.find("TeamEdition") != std::string::npos)
							item["team_edition"] = ProductAttribute_TeamEditionWrapper(a.memory_address).GetId();
					}
					if (!kinds.empty())
						item["attributes"] = kinds;
				}
			}
			list.push_back(item);
		}
		loadout["items"] = list;
		return loadout;
	}

	void RunRecorder::Begin(nlohmann::json run, CarWrapper car)
	try
	{
		if (recording || !*enabled)
			return;
		std::string player = *playerName;
		if (player.empty())
			player = gameWrapper->GetPlayerName().ToString();
		if (!text::Valid(player)) throw std::runtime_error("Player name is not valid UTF-8");
		run["format"] = kGhostFormatVersion;
		run["plugin_version"] = pluginVersion;
		run["player"] = player;
		run["loadout"] = CaptureLoadout(car);
		if (!text::Valid(run["loadout"].value("preset", "")))
			throw std::runtime_error("Preset name is not valid UTF-8");
		run["recording"]["frames"] = "every physics tick, timed on world time from the run start";

		const std::string name = std::format("{}_{}", run.value("date", ""), run.value("run_id", "run"));
		partPath = root / MapId(run.value("map", "")) / "runs" / (name + ".rlghost.part");
		pending.clear();
		frameCount = 0;
		chunkStart = 0;
		deaths = 0;
		lastFrameTime = -1.0;
		Job job{ Job::Kind::Open, partPath };
		job.bytes = FileStart();
		const auto header = MakeJsonRecord(GhostRecord::Header, run);
		if (header.size() > 1024 * 1024) throw std::runtime_error("Recording header too large");
		job.bytes.insert(job.bytes.end(), header.begin(), header.end());
		Push(std::move(job));
		recording = true;
	}
	catch (const std::exception& e)
	{
		recording = false;
		partPath.clear();
		LOG("Rings ++: could not start ghost recording. CSV logging continues. {}", e.what());
	}

	void RunRecorder::AddFrame(const GhostFrame& frame)
	{
		// Time only goes forward within a run. After a reload the new map's world
		// time starts again from 0 for a few ticks before the run is ended.
		if (!recording || !std::isfinite(frame.time) || frame.time < 0 || frame.time < lastFrameTime)
			return;
		if (frame.pauseBefore > 0.0)
		{
			FlushFrames();
			const nlohmann::json e = { { "kind", "pause" }, { "frame", frameCount }, { "seconds", frame.pauseBefore } };
			Push({ Job::Kind::Bytes, partPath, MakeJsonRecord(GhostRecord::Event, e) });
		}
		lastFrameTime = frame.time;
		if (pending.empty())
			pending.reserve(kFramesPerChunk);
		pending.push_back(frame);
		frameCount++;
		if (pending.size() >= static_cast<size_t>(kFramesPerChunk))
			FlushFrames();
	}

	void RunRecorder::FlushFrames()
	{
		if (pending.empty())
			return;
		Job job{ Job::Kind::Chunk, partPath };
		job.firstFrame = chunkStart;
		chunkStart += static_cast<std::uint32_t>(pending.size());
		job.frames = std::move(pending);
		pending.clear();
		Push(std::move(job));
	}

	// Events follow the frames recorded before them, so the chunk goes first.
	void RunRecorder::LevelCleared(nlohmann::json level)
	{
		if (!recording)
			return;
		FlushFrames();
		level["kind"] = "level_cleared";
		level["frame"] = frameCount;
		Push({ Job::Kind::Bytes, partPath, MakeJsonRecord(GhostRecord::Event, level) });
	}

	void RunRecorder::Death(int level)
	{
		if (!recording)
			return;
		FlushFrames();
		deaths++;
		const nlohmann::json e = { { "kind", "death" }, { "frame", frameCount }, { "level", level }, { "deaths", deaths } };
		Push({ Job::Kind::Bytes, partPath, MakeJsonRecord(GhostRecord::Event, e) });
	}

	void RunRecorder::CancelLastDeath()
	{
		if (!recording)
			return;
		FlushFrames();
		deaths = std::max(0, deaths - 1);
		const nlohmann::json e = { { "kind", "death_cancelled" }, { "frame", frameCount } };
		Push({ Job::Kind::Bytes, partPath, MakeJsonRecord(GhostRecord::Event, e) });
	}

	void RunRecorder::InvalidateRetention()
	{
		std::lock_guard lock(retentionMutex);
		++generation;
	}

	std::vector<std::string> RunRecorder::HistoryStamps(const std::filesystem::path& folder)
	{
		if (!folder.is_absolute()) return {};
		std::vector<std::string> stamps;
		for (auto file : { "levels.csv", "run_ends.csv", "imported_runs.csv" })
		{
			auto stamp = library::FileStamp(folder / file);
			if (stamp.empty()) return {};
			stamps.push_back(std::move(stamp));
		}
		return stamps;
	}

	void RunRecorder::End(nlohmann::json result, std::set<std::string> keep, bool allowRetention,
		std::filesystem::path history, std::vector<std::string> stamps)
	{
		auto candidates = std::exchange(retentionCandidates, std::nullopt);
		auto eligible = std::exchange(eligibleRecordings, {});
		if (!recording)
			return;
		FlushFrames();
		recording = false;
		result["frames"] = frameCount;
		Job job{ Job::Kind::Finish, partPath };
		job.result = std::move(result);
		job.keep = std::move(keep);
		job.candidates = std::move(candidates);
		job.eligible = std::move(eligible);
		job.history = std::move(history);
		job.historyStamps = std::move(stamps);
		job.generation = generation.load();
		job.keepMode = allowRetention ? *keepMode : 0;
		job.keepLast = std::max(0, *keepLast);
		Push(std::move(job));
	}

	void RunRecorder::Push(Job job)
	{
		{
			std::lock_guard lock(mutex);
			jobs.push_back(std::move(job));
		}
		wake.notify_one();
	}

	void RunRecorder::Report(std::string message)
	{
		std::lock_guard lock(reportMutex);
		reports.push_back(std::move(message));
	}

	bool RunRecorder::Poll(std::vector<GhostTarget>& deleted, const std::string& currentMap)
	{
		bool refresh;
		std::vector<std::string> messages;
		{
			std::lock_guard lock(reportMutex);
			messages.swap(reports);
			deleted.swap(deletedGhosts);
			refresh = std::exchange(refreshPicker, false) || (!publishedMaps.empty() && publishedMaps.contains(MapId(currentMap)));
			publishedMaps.clear();
		}
		for (const std::string& m : messages)
			LOG("Rings ++: {}", m);
		return refresh;
	}

	void RunRecorder::Share(ShareAction action, std::filesystem::path path,
		GhostTarget target, std::string displayName)
	{
		Job job{ Job::Kind::Share };
		job.action = action;
		job.target = std::move(target);
		job.displayName = std::move(displayName);
		job.path = std::move(path);
		{
			std::lock_guard lock(reportMutex);
			if (sharing.busy)
			{
				sharing.missedRequest = true;
				sharing.message = "Ghost sharing is busy. Try your last request again when it finishes.";
				return;
			}
			sharing = { true, action == ShareAction::Export ? "Exporting ghost..." :
				action == ShareAction::Import ? "Importing ghost..." :
				action == ShareAction::Rename ? "Saving ghost name..." :
				action == ShareAction::Remove ? "Moving ghost to the Recycle Bin..." : "Checking inbox..." };
		}
		Push(std::move(job));
	}

	void RunRecorder::ProcessShare(const Job& job)
	{
		std::string message;
		bool deleted = false;
		try
		{
			const auto folders = library::Library::At(root.parent_path());
			if (!folders.Ensure())
				message = "Could not create the ghost sharing folders. Check folder permissions.";
			else if (job.action == ShareAction::Rename || job.action == ShareAction::Remove)
			{
				// A queued request must still refer to the file shown in the popup.
				const auto& target = job.target;
				const auto folder = root / MapId(target.map);
				const auto h = ReadGhostHeader(job.path);
				if (target.stamp.empty() || library::FileStamp(job.path) != target.stamp ||
					target.key.empty() || library::KeyOf(h) != target.key || h.value("map", "") != target.map)
					message = "Recording changed or missing. Refresh runs and try again.";
				else if (job.action == ShareAction::Rename)
				{
					const auto result = library::RenameGhost(folder, target.key, job.displayName);
					message = !result.ok ? result.error : result.name.empty() ? "Original name restored." : "Ghost renamed.";
				}
				else
				{
					const auto result = library::DeleteGhost(folder, job.path, target.key, target.stamp, target.map);
					deleted = result.ok;
					message = result.error.empty() ? "Ghost moved to the Recycle Bin." : result.error;
					if (deleted)
					{
						try { RebuildIndex(folder); }
						catch (const std::exception&) { message += " Could not rebuild the index."; }
					}
				}
			}
			else if (job.action == ShareAction::Export)
			{
				if (job.target.key.empty() || job.target.stamp.empty())
					throw std::runtime_error("Refresh runs and choose the recording again.");
				const auto result = library::ExportRun(folders, job.path, job.target.key, job.target.map, job.target.stamp);
				if (!result.ok)
					message = result.error;
				else
				{
					message = "Exported " + library::PathText(result.destination.filename()) + ".";
					if (!stopping)
					{
						const auto init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
						const auto opened = ShellExecuteW(nullptr, L"open", folders.exports.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
						if (SUCCEEDED(init)) CoUninitialize();
						if (reinterpret_cast<INT_PTR>(opened) <= 32)
							message += " Could not open " + library::PathText(folders.exports) + ".";
					}
				}
			}
			else
			{
				std::vector<library::ImportOutcome> outcomes;
				if (job.action == ShareAction::Import)
					outcomes.push_back(library::ImportFile(folders, job.path, false));
				else
					outcomes = library::ImportInbox(folders, &stopping);
				message = library::Summary(outcomes);
				for (const auto& map : library::MapsToReindex(outcomes))
				{
					try { RebuildIndex(folders.MapFolder(map)); }
					catch (const std::exception&) { message += " Could not rebuild the index for " + map + "."; }
				}
			}
		}
		catch (const std::exception& e)
		{
			// A failed import must never close an unrelated recording in WriterLoop.
			message = std::format("Ghost operation failed. {}", e.what());
		}
		std::lock_guard lock(reportMutex);
		if (deleted)
		{
			deletedGhosts.push_back(job.target);
		}
		refreshPicker |= job.action != ShareAction::Export;
		reports.push_back(message);
		// A fast job can finish before the settings window draws the busy message.
		if (sharing.missedRequest)
			message += " Another request was skipped while busy. Please retry it.";
		sharing = { false, std::move(message) };
	}

	void RunRecorder::WriterLoop()
	{
		for (;;)
		{
			Job job;
			{
				std::unique_lock lock(mutex);
				if (indexRetries.empty())
					wake.wait(lock, [this] { return !jobs.empty(); });
				else if (!wake.wait_until(lock, retryIndexAt, [this] { return !jobs.empty(); }))
				{
					lock.unlock();
					const auto retry = std::exchange(indexRetries, {});
					for (const auto& folder : retry)
					{
						if (stopping) break;
						try { RebuildIndex(folder); }
						catch (const std::exception&) { /* rescheduled by RebuildIndex */ }
					}
					continue;
				}
				job = std::move(jobs.front());
				jobs.pop_front();
			}
			if (job.kind == Job::Kind::Stop)
			{
				if (out.is_open())
					out.close(); // a run still open stays a .part file and is finished next load
				return;
			}
			try
			{
				ProcessJob(job);
				if (out.is_open() && !out.good())
					throw std::runtime_error("write failed");
			}
			catch (const std::exception& e)
			{
				// Never finalize a failed write as a completed run or prune on its behalf.
				if (out.is_open())
					out.close();
				openPart.clear();
				Report(std::format("recorder operation failed: {}", e.what()));
			}
		}
	}

	void RunRecorder::ProcessJob(Job& job)
	{
		switch (job.kind)
		{
		case Job::Kind::Stop: return;
		case Job::Kind::Share: if (!stopping) ProcessShare(job); return;
		case Job::Kind::Open:
		{
			if (out.is_open())
				out.close();
			std::error_code error;
			std::filesystem::create_directories(job.path.parent_path(), error);
			openPart.clear();
			if (error)
				throw std::system_error(error, "creating recording folder");
			if (std::filesystem::exists(job.path, error) || error)
			{
				Report("cannot safely create recording, leaving existing files untouched.");
				break;
			}
			out.open(job.path, std::ios::binary | std::ios::trunc);
			if (!out.is_open())
			{
				Report(std::format("could not create the run file {}, this run is not recorded.", rings::text::Path(job.path)));
				break;
			}
			openPart = job.path;
			out.write(reinterpret_cast<const char*>(job.bytes.data()), static_cast<std::streamsize>(job.bytes.size()));
			out.flush();
			break;
		}
		case Job::Kind::Chunk:
		{
			if (!out.is_open() || job.path != openPart)
				break;
			std::vector<std::uint8_t> payload;
			if (!EncodeChunk(job.frames, job.firstFrame, payload))
				throw std::runtime_error("could not compress frames, leaving partial recording for recovery");
			const auto record = MakeRecord(GhostRecord::Chunk, payload);
			out.write(reinterpret_cast<const char*>(record.data()), static_cast<std::streamsize>(record.size()));
			out.flush();
			break;
		}
		case Job::Kind::Bytes:
			if (out.is_open() && job.path == openPart)
			{
				out.write(reinterpret_cast<const char*>(job.bytes.data()), static_cast<std::streamsize>(job.bytes.size()));
				out.flush();
			}
			break;
		case Job::Kind::Finish:
		{
			if (!out.is_open() || job.path != openPart)
				break;
			out.close();
			openPart.clear();
			if (!out.good())
				throw std::runtime_error("could not close recording, leaving partial recording for recovery");
			if (Finalize(job.path, job.result))
			{
				const std::filesystem::path runs = job.path.parent_path();
				try { ApplyRetention(runs, job); }
				catch (const std::exception&) { Report("Retention paused. Could not verify the recordings."); }
				RebuildIndex(runs.parent_path());
			}
			break;
		}
		case Job::Kind::Recover:
			RecoverParts(openPart);
			break;
		}
	}

	// <name>.rlghost.part becomes <name>.rlghost: the header gets the result, the
	// level table and the checksum are added, and every chunk and event is copied
	// as it was.
	bool RunRecorder::Finalize(const std::filesystem::path& part, nlohmann::json result, std::string expected)
	{
		FileHandle source{ CreateFileW(part.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr) };
		const auto stamp = library::FileStamp(part);
		if (source.value == INVALID_HANDLE_VALUE || stamp.empty() || (!expected.empty() && stamp != expected))
			throw std::runtime_error("Partial recording is busy or changed. Kept " + text::Path(part));
		std::vector<std::uint8_t> data;
		const GhostRun run = ReadGhostFile(part, false, data);
		if (!run.ok || !run.header.is_object())
		{
			Report(std::format("{} is not a readable run file ({}), left as it is.", rings::text::Path(part.filename()), run.error));
			return false;
		}

		nlohmann::json header = run.header;
		result["truncated"] = run.truncated;
		header["result"] = result;
		std::vector<std::uint8_t> file = FileStart();
		const auto headerRecord = MakeJsonRecord(GhostRecord::Header, header);
		if (headerRecord.size() > 1024 * 1024) throw std::runtime_error("Final header too large. Kept " + text::Path(part));
		file.insert(file.end(), headerRecord.begin(), headerRecord.end());
		const auto levels = MakeJsonRecord(GhostRecord::Levels, LevelTable(run.events));
		file.reserve(file.size() + levels.size() + data.size() + 9);
		file.insert(file.end(), levels.begin(), levels.end());

		// Copy the chunk and event records, whole ones only.
		size_t pos = 6;
		while (pos + 5 <= data.size())
		{
			const std::uint32_t length = data[pos + 1] | (data[pos + 2] << 8) | (data[pos + 3] << 16)
				| (static_cast<std::uint32_t>(data[pos + 4]) << 24);
			if (pos + 5 + length > data.size())
				break;
			const auto type = static_cast<GhostRecord>(data[pos]);
			if (type == GhostRecord::Chunk || type == GhostRecord::Event)
				file.insert(file.end(), data.begin() + static_cast<std::ptrdiff_t>(pos),
					data.begin() + static_cast<std::ptrdiff_t>(pos + 5 + length));
			pos += 5 + length;
		}
		const std::uint32_t crc = Crc32(file.data(), file.size());
		const std::vector<std::uint8_t> crcBytes = { static_cast<std::uint8_t>(crc), static_cast<std::uint8_t>(crc >> 8),
			static_cast<std::uint8_t>(crc >> 16), static_cast<std::uint8_t>(crc >> 24) };
		const auto checksum = MakeRecord(GhostRecord::Checksum, crcBytes);
		file.insert(file.end(), checksum.begin(), checksum.end());

		std::filesystem::path final = part;
		final.replace_extension(); // drops .part
		// Publish without replacing any recording that appeared during staging.
		csv::Publish(final, { reinterpret_cast<const char*>(file.data()), file.size() }, false);
		{
			std::lock_guard lock(reportMutex);
			publishedMaps.insert(library::PathText(final.parent_path().parent_path().filename()));
		}
		CloseHandle(source.value);
		source.value = INVALID_HANDLE_VALUE;
		FileHandle cleanup{ CreateFileW(part.c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr) };
		FILE_DISPOSITION_INFO disposition{ TRUE };
		if (cleanup.value == INVALID_HANDLE_VALUE || library::FileStamp(part) != stamp ||
			!SetFileInformationByHandle(cleanup.value, FileDispositionInfo, &disposition, sizeof(disposition)))
			Report("Recording saved. Could not safely clean up " + text::Path(part));
		Report(std::format("run file saved: {} ({:.2f} MB, {} frames, {} chunks{}).", rings::text::Path(final),
			file.size() / (1024.0 * 1024.0), result.value("frames", 0), run.chunks, run.truncated ? ", the end was cut off" : ""));
		return true;
	}

	void RunRecorder::RecoverOne(const std::filesystem::path& path, bool& any)
	{
		const auto stamp = library::FileStamp(path);
		if (stamp.empty()) throw std::runtime_error("cannot verify file identity");
		// Release decoded frames before finalization buffers a second copy.
		nlohmann::json result = { { "end_reason", "game closed" }, { "completed", false } };
		{
			const GhostRun run = ReadGhostFile(path, true);
			if (!run.ok || run.badChunks || !run.header.is_object() || run.frames.empty() ||
				run.frames.front().time < 0 || run.frames.back().time > 86400 ||
				!std::is_sorted(run.frames.begin(), run.frames.end(), [](const auto& a, const auto& b) { return a.time < b.time; }) ||
				library::KeyOf(run.header).empty() || run.header.value("map", "").empty())
				throw std::runtime_error(run.error.empty() ? "unreadable partial recording" : run.error);
			int levels = 0, deaths = 0;
			for (const auto& e : run.events)
			{
				if (!e.is_object() || !e.contains("kind") || !e.at("kind").is_string())
					throw std::runtime_error("invalid event type");
				const auto kind = e.at("kind").get<std::string>();
				if (kind == "level_cleared")
				{
					if (!e.at("level").is_number_integer() || e.at("level") < 1 || e.at("level") > 1000 ||
						!e.at("frame").is_number_integer() || e.at("frame") < 0 || e.at("frame") > run.frames.size())
						throw std::runtime_error("invalid level event");
					levels = e.at("level").get<int>();
				}
				else if (kind == "death") ++deaths;
				else if (kind == "death_cancelled") deaths = std::max(0, deaths - 1);
			}
			result["levels_reached"] = levels + 1;
			result["deaths"] = deaths;
			result["total_time"] = run.frames.back().time;
			result["frames"] = run.frames.size();
		}
		if (Finalize(path, result, stamp)) any = true;
	}

	void RunRecorder::RecoverParts(const std::filesystem::path& skip)
	{
		namespace fs = std::filesystem;
		std::error_code ec;
		for (fs::directory_iterator maps(root, ec), end; !ec && maps != end; maps.increment(ec))
		{
			const auto folder = maps->path();
			std::error_code error;
			const auto runs = folder / "runs";
			bool any = false;
			if (!fs::is_directory(runs, error))
			{
				if (error && error != std::errc::no_such_file_or_directory)
					Report("Cannot read " + text::Path(runs) + ": " + error.message());
				continue;
			}
			for (fs::directory_iterator it(runs, error); !error && it != end; it.increment(error))
			{
				const auto path = it->path();
				if (path.extension() != ".part" || path.stem().extension() != ".rlghost" || path == skip) continue;
				try { RecoverOne(path, any); }
				catch (const std::exception& e)
				{
					Report(std::format("Preserved {} during recovery: {}", text::Path(path), e.what()));
				}
			}
			if (error) Report("Incomplete recovery scan of " + text::Path(runs) + ": " + error.message());
			if (any || !fs::exists(folder / "index.json", error))
			{
				try { RebuildIndex(folder); }
				catch (const std::exception&) { /* retry without interrupting the next map */ }
			}
		}
		if (ec && ec != std::errc::no_such_file_or_directory)
			Report("Incomplete map scan: " + ec.message());
	}

	// Keep the winning file open without write/delete sharing while pruning.
	void RunRecorder::ApplyRetention(const std::filesystem::path& runsFolder, const Job& job)
	{
		auto stale = [&] { return stopping || generation.load() != job.generation; };
		if (stale() || job.keepMode < 1 || job.keepMode > 2 || !job.candidates ||
			job.candidates->empty() || job.historyStamps.empty() || HistoryStamps(job.history) != job.historyStamps)
			return;

		auto final = job.path;
		final.replace_extension();
		const auto map = ReadGhostHeader(final).at("map").get<std::string>();
		if (map.empty() || runsFolder != root / MapId(map) / "runs") return;
		struct Recording
		{
			std::filesystem::path path;
			library::GhostKey key;
			std::string stamp;
			double finish;
		};
		std::vector<Recording> files;
		std::set<std::string> seen;
		double fastest = std::numeric_limits<double>::infinity();
		for (const auto& entry : std::filesystem::directory_iterator(runsFolder))
		{
			if (stale()) return;
			if (entry.path().extension() != ".rlghost") continue;
			const auto stamp = library::FileStamp(entry.path());
			if (stamp.empty()) return;
			const auto header = ReadGhostHeader(entry.path());
			const auto key = library::KeyOf(header);
			if (library::FileStamp(entry.path()) != stamp) return;
			const auto malformed = [&] {
				Report("Retention skipped an invalid recording. Check " + library::PathText(entry.path()));
			};
			if (key.empty() || !header.contains("map") || !header.at("map").is_string() ||
				!header.contains("result") || !header.at("result").contains("completed") ||
				!header.at("result").at("completed").is_boolean())
			{
				malformed();
				continue;
			}
			if (header.at("map") != map || !seen.insert(key.runId).second)
			{
				Report("Retention paused. Check map or duplicate run ID in " + library::PathText(entry.path()));
				return;
			}
			const auto& result = header.at("result");
			double finish = 0;
			if (result.at("completed").get<bool>() && job.eligible.contains(key.runId))
			{
				if (result.contains("total_time") && result.at("total_time").is_number())
					finish = result.at("total_time").get<double>();
				if (!std::isfinite(finish) || finish <= 0 || finish > 86400)
				{
					malformed();
					continue;
				}
				if (finish < fastest) fastest = finish;
			}
			files.push_back({ entry.path(), key, stamp, finish });
		}
		std::sort(files.begin(), files.end(), [](const Recording& a, const Recording& b) { return a.path < b.path; });
		// If the nominal winner cannot play, keep every file for diagnosis.
		struct Handle
		{
			HANDLE value = INVALID_HANDLE_VALUE;
			~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
		} winner;
		if (std::isfinite(fastest))
		{
			const auto& first = *std::find_if(files.begin(), files.end(),
				[&](const Recording& f) { return f.finish == fastest; });
			winner.value = CreateFileW(first.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
				OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
			if (winner.value == INVALID_HANDLE_VALUE || library::FileStamp(first.path) != first.stamp ||
				!library::Playable(ReadGhostFile(first.path, true), map, first.key))
			{
				Report("Could not verify the fastest playable recording. Keeping all files.");
				return;
			}
		}
		for (size_t i = 0; i < files.size(); ++i)
		{
			const auto& f = files[i];
			if (stale()) return;
			if (!library::MayPrune(job.keepMode, job.keepLast, files.size() - i - 1,
				job.candidates->contains(f.key.runId), job.keep.contains(f.key.runId), f.finish == fastest)) continue;
			if (!library::Playable(ReadGhostFile(f.path, true), map, f.key))
			{
				Report("Retention paused. Could not verify playback of " + library::PathText(f.path));
				return;
			}
			// Bind the disposition to the verified handle, never to a re-resolved path.
			Handle victim{ CreateFileW(f.path.c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
				nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr) };
			if (victim.value == INVALID_HANDLE_VALUE || library::FileStamp(f.path) != f.stamp ||
				HistoryStamps(job.history) != job.historyStamps) return;
			{
				std::lock_guard lock(retentionMutex);
				if (stale()) return;
				FILE_DISPOSITION_INFO disposition{ TRUE };
				if (!SetFileInformationByHandle(victim.value, FileDispositionInfo, &disposition, sizeof(disposition))) return;
			}
			CloseHandle(victim.value);
			victim.value = INVALID_HANDLE_VALUE;
			std::lock_guard lock(reportMutex);
			deletedGhosts.push_back({ map, f.key, f.stamp });
			publishedMaps.insert(MapId(map));
		}
	}

	// index.json lists the map's runs from the files' headers. It is only ever
	// derived, so it can be deleted or go stale without losing anything.
	void RunRecorder::RebuildIndex(const std::filesystem::path& mapFolder)
	{
		try
		{
			WriteIndex(mapFolder);
			indexRetries.erase(mapFolder);
		}
		catch (const std::exception& e)
		{
			indexRetries.insert(mapFolder);
			retryIndexAt = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			Report(std::format("Will retry index for {}: {}", text::Path(mapFolder), e.what()));
			throw;
		}
	}

	void RunRecorder::WriteIndex(const std::filesystem::path& mapFolder)
	{
		std::error_code error;
		nlohmann::json runs = nlohmann::json::array();
		std::string mapName;
		for (const char* sub : { "runs", "imported" })
		{
			const std::filesystem::path folder = mapFolder / sub;
			if (!std::filesystem::is_directory(folder, error))
			{
				if (error && error != std::errc::no_such_file_or_directory) throw std::system_error(error);
				continue;
			}
			for (const auto& entry : std::filesystem::recursive_directory_iterator(folder))
			{
				if (entry.path().extension() != ".rlghost") continue;
				try
				{
					const auto h = ReadGhostHeader(entry.path());
					if (!h.is_object() || !h.at("result").is_object() || library::KeyOf(h).empty())
						throw std::runtime_error("invalid header or result");
					const auto& result = h.at("result");
					const auto map = h.at("map").get<std::string>();
					const auto relative = entry.path().lexically_relative(mapFolder).generic_u8string();
					runs.push_back({ { "file", std::string(relative.begin(), relative.end()) },
						{ "imported", std::string(sub) == "imported" }, { "run_id", h.value("run_id", "") },
						{ "date", h.value("date", "") }, { "start_time", h.value("start_time", "") },
						{ "player", h.value("player", "") }, { "mode", h.value("mode", "") },
						{ "end_reason", result.value("end_reason", "") }, { "completed", result.value("completed", false) },
						{ "total_time", result.value("total_time", 0.0) }, { "deaths", result.value("deaths", 0) },
						{ "levels_reached", result.value("levels_reached", 0) }, { "frames", result.value("frames", 0) },
						{ "size", entry.file_size() } });
					mapName = map;
				}
				catch (const std::exception& e)
				{
					Report(std::format("Skipped {} in index: {}", text::Path(entry.path()), e.what()));
				}
			}
		}
		const nlohmann::json index = { { "map", mapName }, { "note", "Rebuilt from the run files, safe to delete." }, { "runs", runs } };
		csv::Publish(mapFolder / "index.json", index.dump(2), true);
	}

	std::filesystem::path RunRecorder::Find(const std::string& query) const
	{
		std::error_code error;
		std::filesystem::path best;
		std::filesystem::file_time_type bestTime{};
		if (!std::filesystem::is_directory(root, error))
			return best;
		const bool newest = query.empty() || query == "last";
		for (const auto& entry : std::filesystem::recursive_directory_iterator(root, error))
		{
			const std::filesystem::path path = entry.path();
			const std::string name = library::PathText(path.filename());
			if (path.extension() != ".rlghost" && !name.ends_with(".rlghost.part"))
				continue;
			if (!newest && name.find(query) == std::string::npos)
				continue;
			const auto time = std::filesystem::last_write_time(path, error);
			if (best.empty() || time > bestTime)
			{
				best = path;
				bestTime = time;
			}
		}
		return best;
	}
}
