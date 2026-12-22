#include "pch.h"
#include "library/GhostShare.h"
#include "FileText.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <fstream>
#include <limits>
#include <set>

namespace fs = std::filesystem;

namespace rings::library
{
	namespace
	{
		bool IsContinuation(unsigned char c) { return (c & 0xC0) == 0x80; }

		void TrimEnd(std::string& text, std::string_view chars)
		{
			while (!text.empty() && chars.find(text.back()) != std::string_view::npos)
				text.pop_back();
		}

		// Keeps ASCII letters and digits and any UTF-8 bytes, drops the rest.
		std::string Compact(std::string_view text)
		{
			std::string out;
			for (const char c : text)
			{
				const auto u = static_cast<unsigned char>(c);
				if (u >= 0x80 || std::isalnum(u))
					out += c;
			}
			return out;
		}

		bool EndsWith(std::string_view text, std::string_view tail)
		{
			if (text.size() < tail.size())
				return false;
			for (size_t i = 0; i < tail.size(); i++)
				if (std::tolower(static_cast<unsigned char>(text[text.size() - tail.size() + i])) != tail[i])
					return false;
			return true;
		}

		bool IsPartFile(const fs::path& path) { return EndsWith(PathText(path.filename()), ".rlghost.part"); }
		bool IsGhostFile(const fs::path& path) { return EndsWith(PathText(path.filename()), ".rlghost"); }

		// Optional fields may be absent in earlier recordings. If present they
		// must be safe to read with the types used by the picker and index.
		bool ValidHeaderTypes(const nlohmann::json& h)
		{
			if (!h.is_object())
				return false;
			for (const char* field : { "map", "player", "run_id", "date", "start_time", "mode" })
				if (h.contains(field) && !h.at(field).is_string())
					return false;
			if (h.contains("speed_trigger_start") && !h.at("speed_trigger_start").is_boolean())
				return false;
			if (h.contains("loadout"))
			{
				const auto& loadout = h.at("loadout");
				if (!loadout.is_object() || !loadout.contains("body") || !loadout["body"].is_number_integer() ||
					loadout["body"] < 1 || loadout["body"] > INT_MAX)
					return false;
			}
			if (!h.contains("result"))
				return true;
			const auto& result = h.at("result");
			if (!result.is_object() ||
				(result.contains("completed") && !result.at("completed").is_boolean()) ||
				(result.contains("end_reason") && !result.at("end_reason").is_string()) ||
				(result.contains("total_time") && !result.at("total_time").is_number()))
				return false;
			for (const char* field : { "levels_reached", "deaths", "frames" })
				if (result.contains(field) && !result.at(field).is_number_integer())
					return false;
			return true;
		}

		// dir/name, or dir/<stem> (2)<ext> ... if taken. ext is ".rlghost" or ".rlghost.part" when present.
		fs::path UniquePath(const fs::path& dir, const std::string& name)
		{
			std::error_code error;
			if (name.empty() || !rings::text::Valid(name)) return {};
			fs::path candidate = dir / Utf8Path(name);
			if (!fs::exists(candidate, error))
				return candidate;
			std::string stem = name, ext;
			if (const size_t at = name.find(".rlghost"); at != std::string::npos)
			{
				stem = name.substr(0, at);
				ext = name.substr(at);
			}
			for (int n = 2; n < 1000; n++)
			{
				candidate = dir / Utf8Path(std::format("{} ({}){}", stem, n, ext));
				if (!fs::exists(candidate, error))
					return candidate;
			}
			return {};
		}

		// Publish the exact bytes we validated, even if the source changes afterwards.
		bool CopyAtomic(const std::vector<std::uint8_t>& bytes, const fs::path& dest, std::string& error)
		{
			if (dest.empty())
			{
				error = "could not find a free file name";
				return false;
			}
			std::error_code ec;
			fs::create_directories(dest.parent_path(), ec);
			// Neither the staging copy nor publication may replace an existing
			// file, even if another copy appears after UniquePath returned.
			const auto tmp = UniquePath(dest.parent_path(), PathText(dest.filename()) + ".tmp");
			HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file == INVALID_HANDLE_VALUE)
			{
				error = "could not create the temporary copy";
				return false;
			}
			DWORD written = 0;
			const bool ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)
				&& written == bytes.size() && FlushFileBuffers(file);
			if (!CloseHandle(file) || !ok)
			{
				fs::remove(tmp, ec);
				error = "could not finish the temporary copy";
				return false;
			}
			if (!MoveFileW(tmp.c_str(), dest.c_str()))
			{
				fs::remove(tmp, ec);
				error = "could not write " + PathText(dest.filename());
				return false;
			}
			return true;
		}

		// Moves an inbox file to inbox/rejected and writes <name>.txt with the reason.
		fs::path Reject(const Library& library, const fs::path& source, const std::string& reason)
		{
			std::error_code ec;
			fs::create_directories(library.rejected, ec);
			const fs::path dest = UniquePath(library.rejected, PathText(source.filename()));
			if (dest.empty() || !MoveFileExW(source.c_str(), dest.c_str(), MOVEFILE_COPY_ALLOWED))
				return {};
			fs::path note = dest;
			note += ".txt";
			const auto message = "Rings ++ did not import " + PathText(source.filename()) + ": " + reason + ".\n";
			std::string error;
			CopyAtomic({ message.begin(), message.end() }, note, error);
			return dest;
		}

		std::string Plural(size_t n, const char* one, const char* many) { return std::format("{} {}", n, n == 1 ? one : many); }
	}

	GhostKey KeyOf(const nlohmann::json& header)
	{
		if (!header.is_object())
			return {};
		GhostKey key;
		if (header.contains("player") && header.at("player").is_string())
			key.player = header.at("player").get<std::string>();
		if (header.contains("run_id") && header.at("run_id").is_string())
			key.runId = header.at("run_id").get<std::string>();
		return key;
	}

	std::string MapIdFor(std::string_view mapName)
	{
		std::string id;
		for (const char c : mapName)
		{
			if (std::isalnum(static_cast<unsigned char>(c)))
				id += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			else if (!id.empty() && id.back() != '-')
				id += '-';
		}
		while (!id.empty() && id.back() == '-')
			id.pop_back();
		return id.empty() ? "map" : id;
	}

	std::string SafeName(std::string_view name)
	{
		static constexpr std::string_view kBad = "<>:\"/\\|?*";
		std::string out;
		for (const char c : name)
		{
			const auto u = static_cast<unsigned char>(c);
			out += (u < 0x20 || u == 0x7F || kBad.find(c) != std::string_view::npos) ? '_' : c;
		}
		const size_t first = out.find_first_not_of(' ');
		out = first == std::string::npos ? std::string{} : out.substr(first);
		if (out.size() > 64)
		{
			size_t cut = 64;
			while (cut > 0 && IsContinuation(static_cast<unsigned char>(out[cut])))
				cut--;
			out.resize(cut);
		}
		TrimEnd(out, ". ");
		if (out.empty())
			return "Unknown player";

		std::string base = out.substr(0, out.find('.'));
		TrimEnd(base, " ");
		for (char& c : base)
			c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
		static const std::set<std::string> kReserved = { "CON", "PRN", "AUX", "NUL",
			"COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
			"LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9" };
		if (kReserved.contains(base))
			out = "_" + out;
		return out;
	}

	std::string FileTime(double seconds)
	{
		if (!std::isfinite(seconds) || seconds < 0 || seconds >= (std::numeric_limits<long long>::max)() / 100.0)
			seconds = 0;
		const long long cs = std::llround(seconds * 100.0);
		const long long h = cs / 360000, m = cs / 6000 % 60, s = cs / 100 % 60, c = cs % 100;
		if (h > 0)
			return std::format("{}-{:02}-{:02}.{:02}", h, m, s, c);
		return std::format("{}-{:02}.{:02}", m, s, c);
	}

	std::string ExportFileName(const nlohmann::json& header)
	{
		if (!ValidHeaderTypes(header))
			return "Map_Unknown player_partial_run.rlghost";
		const auto& h = header;
		std::string map = Compact(h.value("map", ""));
		if (map.empty())
			map = "Map";
		map = SafeName(map);
		const std::string player = SafeName(h.value("player", ""));
		std::string runId = h.value("run_id", "");
		runId = runId.empty() ? "run" : SafeName(runId);

		const nlohmann::json result = h.value("result", nlohmann::json::object());
		std::string time;
		if (result.is_object() && result.value("completed", false))
			time = FileTime(result.value("total_time", 0.0));
		else if (result.is_object() && result.value("levels_reached", 0) > 0)
			time = std::format("partial-L{}", result.value("levels_reached", 0));
		else
			time = "partial";
		return std::format("{}_{}_{}_{}.rlghost", map, player, time, runId);
	}

	fs::path Utf8Path(std::string_view text)
	{
		if (!rings::text::Valid(text)) return {};
		try { return fs::path(std::u8string(text.begin(), text.end())); }
		catch (const std::system_error&) { return {}; }
	}

	std::string PathText(const fs::path& path)
	{
		return rings::text::Path(path);
	}

	GhostCheck CheckGhost(const GhostRun& run, bool partFile)
	{
		GhostCheck check;
		auto fail = [&check](std::string reason) { check.ok = false; check.reason = std::move(reason); return check; };
		if (partFile)
			return fail("the recording is still open (.rlghost.part). Rings ++ closes it the next time the game loads, then share the .rlghost file it becomes");
		if (!run.ok)
			return fail(run.error.empty() ? "it is not a Rings ++ ghost file" : run.error);
		if (run.truncated)
			return fail("the file is cut short, it may not have finished downloading or copying");
		if (!run.hasChecksum)
			return fail("the file has no checksum, so the recording was never finished");
		if (!run.checksumOk)
			return fail("the checksum does not match, the file is damaged or was edited");
		if (run.badChunks > 0)
			return fail("one or more frame chunks could not be read");
		if (!run.header.is_object())
			return fail("the file has no header");
		if (!ValidHeaderTypes(run.header))
			return fail("the recording header has invalid fields");

		check.mapName = run.header.value("map", "");
		check.player = run.header.value("player", "");
		check.runId = run.header.value("run_id", "");
		if (check.mapName.empty())
			return fail("the file does not say which map it is for");
		if (check.runId.empty())
			return fail("the file has no run id");
		if (check.runId.find('\0') != std::string::npos || check.mapName.find('\0') != std::string::npos ||
			check.player.find('\0') != std::string::npos)
			return fail("the recording has invalid name or ID fields");
		if (run.frames.empty())
			return fail("the file has no recorded frames");
		if (!std::is_sorted(run.frames.begin(), run.frames.end(),
			[](const GhostFrame& a, const GhostFrame& b) { return a.time < b.time; }))
			return fail("the recording's timestamps go backwards");
		if (run.frames.front().time < 0 || run.frames.back().time > 86400)
			return fail("the recording has invalid frame times");
		if (!run.header.contains("result"))
			return fail("the recording has no run totals");
		const auto& result = run.header.at("result");
		if (!result.contains("frames") || !result.contains("total_time"))
			return fail("the recording is missing the frame count or total time");
		const double time = result.at("total_time").get<double>();
		if (!std::isfinite(time) || time < 0 || time > 86400 || result.at("frames") != run.frames.size())
			return fail("the recording has invalid totals");
		if (!run.header.contains("loadout"))
			return fail("the recording has no car loadout");
		if (run.levels.is_null())
			return fail("the recording has no level table");
		if (!run.levels.is_array())
			return fail("the recording has an invalid level table");
		for (const auto& row : run.levels)
		{
			if (!row.is_object() || !row.contains("level") || !row["level"].is_number_integer() ||
				!row.contains("start_frame") || !row["start_frame"].is_number_integer() ||
				!row.contains("end_frame") || !row["end_frame"].is_number_integer() ||
				row["level"] < 1 || row["level"] > 1000 || row["start_frame"] < 0 ||
				row["start_frame"] > row["end_frame"] || row["end_frame"] > run.frames.size())
				return fail("the recording has invalid level or frame numbers");
		}
		check.mapId = MapIdFor(check.mapName);
		check.playerFolder = SafeName(check.player);
		check.ok = true;
		return check;
	}

	MapMatch CompareMap(const nlohmann::json& header, int variables, int objects, std::string_view mapFileHash)
	{
		if (!header.is_object() || !header.contains("fingerprint") || !header.at("fingerprint").is_object())
			return MapMatch::Unknown;
		const nlohmann::json& fp = header.at("fingerprint");
		for (const char* field : { "variables", "objects" })
			if (fp.contains(field) && !fp.at(field).is_number_integer())
				return MapMatch::Unknown;
		const int fileVariables = fp.value("variables", 0);
		const int fileObjects = fp.value("objects", 0);
		if ((fileVariables == 0 && fileObjects == 0) || (variables == 0 && objects == 0))
			return MapMatch::Unknown;
		if (fileVariables != variables || fileObjects != objects)
			return MapMatch::Different;
		std::string fileHash;
		if (header.contains("map_file_hash") && header.at("map_file_hash").is_string())
			fileHash = header.at("map_file_hash").get<std::string>();
		if (!fileHash.empty() && !mapFileHash.empty() && fileHash != mapFileHash)
			return MapMatch::Updated;
		return MapMatch::Same;
	}

	std::string FileStamp(const fs::path& path)
	{
		HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
		if (h == INVALID_HANDLE_VALUE) return {};
		BY_HANDLE_FILE_INFORMATION info{};
		const bool ok = GetFileInformationByHandle(h, &info);
		CloseHandle(h);
		if (!ok || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return {};
		return std::format("{}:{}:{}:{}:{}:{}:{}", info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow,
			info.nFileSizeHigh, info.nFileSizeLow, info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime);
	}

	bool Playable(const GhostRun& run, std::string_view map, const GhostKey& key)
	{
		const auto check = CheckGhost(run, false);
		return check.ok && check.mapName == map && KeyOf(run.header) == key;
	}

	Library Library::At(const fs::path& dataRoot)
	{
		Library library;
		library.maps = dataRoot / "maps";
		library.inbox = dataRoot / "inbox";
		library.rejected = library.inbox / "rejected";
		library.exports = dataRoot / "exports";
		return library;
	}

	bool Library::Ensure() const
	{
		bool ok = true;
		for (const fs::path& folder : { maps, inbox, rejected, exports })
		{
			std::error_code ec;
			fs::create_directories(folder, ec);
			ok = ok && fs::is_directory(folder, ec);
		}
		return ok;
	}

	fs::path Library::MapFolder(std::string_view mapId) const { return maps / Utf8Path(mapId); }

	enum class Match { Missing, Identical, Conflict };
	static Match FindExisting(const Library& library, const GhostCheck& check, const std::vector<std::uint8_t>* bytes)
	{
		const fs::path mapFolder = library.MapFolder(check.mapId);
		for (const char* sub : { "runs", "imported" })
		{
			std::error_code ec;
			const fs::path folder = mapFolder / sub;
			if (!fs::is_directory(folder, ec))
			{
				if (ec && ec != std::errc::no_such_file_or_directory) return Match::Conflict;
				continue;
			}
			for (auto it = fs::recursive_directory_iterator(folder, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
			{
				if (!it->is_regular_file(ec) || !IsGhostFile(it->path()))
					continue;
				const nlohmann::json h = ReadGhostHeader(it->path());
				if (h.is_object() && h.contains("map") && h.at("map") == check.mapName && h.contains("run_id") && h.at("run_id") == check.runId &&
					(h.contains("player") ? h.at("player") == check.player : check.player.empty()))
				{
					if (!bytes) return Match::Identical;
					std::ifstream in(it->path(), std::ios::binary | std::ios::ate);
					if (!in || in.tellg() != static_cast<std::streamoff>(bytes->size())) return Match::Conflict;
					in.seekg(0);
					std::vector<std::uint8_t> existing(bytes->size());
					return in.read(reinterpret_cast<char*>(existing.data()), existing.size()) && existing == *bytes
						? Match::Identical : Match::Conflict;
				}
			}
			if (ec) return Match::Conflict;
		}
		return Match::Missing;
	}

	bool AlreadyHave(const Library& library, const GhostCheck& check)
	{
		return FindExisting(library, check, nullptr) == Match::Identical;
	}

	static ImportOutcome ImportClaim(const Library& library, const fs::path& source, bool fromInbox)
	{
		ImportOutcome outcome;
		outcome.source = source;
		auto reject = [&](ImportResult result, std::string reason) {
			outcome.result = result;
			outcome.reason = std::move(reason);
			if (fromInbox)
				outcome.destination = Reject(library, source, outcome.reason);
			return outcome;
		};

		if (!IsGhostFile(source) && !IsPartFile(source))
			return reject(ImportResult::Rejected, "choose a .rlghost file");
		const auto stamp = FileStamp(source);
		if (stamp.empty()) return { source, ImportResult::Rejected, "could not identify the source file" };
		const bool partFile = IsPartFile(source);
		std::vector<std::uint8_t> bytes;
		const GhostRun run = partFile ? GhostRun{} : ReadGhostFile(source, true, bytes);
		if (FileStamp(source) != stamp) return { source, ImportResult::Rejected, "the source changed during import" };
		const GhostCheck check = CheckGhost(run, partFile);
		outcome.mapName = check.mapName;
		outcome.player = check.player;
		if (!check.ok)
			return reject(ImportResult::Rejected, check.reason);
		const auto existing = FindExisting(library, check, &bytes);
		if (existing == Match::Conflict)
			return reject(ImportResult::Rejected, "matching player and run ID with different or unreadable data, review both copies");
		if (existing == Match::Identical)
			return reject(ImportResult::Duplicate, std::format("{}'s run {} is already in your library", check.player.empty() ? "this player" : check.player, check.runId));

		const std::string date = run.header.value("date", "");
		const std::string name = SafeName(date.empty() ? check.runId : date + "_" + check.runId) + ".rlghost";
		const fs::path folder = library.MapFolder(check.mapId) / "imported" / Utf8Path(check.playerFolder);
		const fs::path dest = UniquePath(folder, name);
		std::string error;
		if (!CopyAtomic(bytes, dest, error))
		{
			// Leave an inbox file where it is, so the next scan tries again.
			outcome.result = ImportResult::Rejected;
			outcome.reason = error + ", the file was left where it is";
			return outcome;
		}
		if (fromInbox)
		{
			HANDLE file = CreateFileW(source.c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
				nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
			FILE_DISPOSITION_INFO disposition{ TRUE };
			if (file == INVALID_HANDLE_VALUE || FileStamp(source) != stamp ||
				!SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)))
				outcome.reason = "Could not clean up the claimed inbox file.";
			if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
		}
		outcome.result = ImportResult::Imported;
		outcome.destination = dest;
		outcome.mapId = check.mapId;
		return outcome;
	}

	ImportOutcome ImportFile(const Library& library, const fs::path& source, bool fromInbox)
	{
		if (!fromInbox) return ImportClaim(library, source, false);
		if (source.parent_path() != library.inbox && source.parent_path() != library.inbox / ".processing")
			return { source, ImportResult::Rejected, "file is outside the inbox" };
		// Move before reading. A new arrival at the original name is never touched.
		const auto work = library.inbox / ".processing";
		std::error_code ec;
		fs::create_directories(work, ec);
		auto claimed = source;
		if (source.parent_path() != work)
		{
			claimed = UniquePath(work, PathText(source.filename()));
			if (ec || claimed.empty() || !MoveFileW(source.c_str(), claimed.c_str()))
				return { source, ImportResult::Rejected, "could not claim the inbox file" };
		}
		auto result = ImportClaim(library, claimed, true);
		if (result.destination.empty()) result.reason += ". Saved in inbox\\.processing for retry";
		result.source = source;
		return result;
	}

	std::vector<ImportOutcome> ImportInbox(const Library& library, const std::atomic_bool* stopping)
	{
		std::vector<fs::path> files;
		std::error_code ec;
		for (const auto& folder : { library.inbox / ".processing", library.inbox })
		{
			for (auto it = fs::directory_iterator(folder, ec); !ec && it != fs::directory_iterator(); it.increment(ec))
			{
				if (stopping && stopping->load()) return {};
				if (it->is_regular_file(ec) && (IsGhostFile(it->path()) || IsPartFile(it->path())))
					files.push_back(it->path());
			}
		}
		std::sort(files.begin(), files.end());
		std::vector<ImportOutcome> outcomes;
		for (const fs::path& file : files)
		{
			if (stopping && stopping->load()) break;
			outcomes.push_back(ImportFile(library, file, true));
		}
		return outcomes;
	}

	std::vector<std::string> MapsToReindex(const std::vector<ImportOutcome>& outcomes)
	{
		std::vector<std::string> maps;
		for (const ImportOutcome& o : outcomes)
			if (o.result == ImportResult::Imported && !o.mapId.empty() && std::find(maps.begin(), maps.end(), o.mapId) == maps.end())
				maps.push_back(o.mapId);
		return maps;
	}

	std::string Summary(const std::vector<ImportOutcome>& outcomes)
	{
		if (outcomes.empty())
			return "No ghost files to import.";
		std::vector<std::string> imported;
		size_t duplicates = 0, rejected = 0, rejectedToFolder = 0;
		std::string firstRejection;
		for (const ImportOutcome& o : outcomes)
		{
			if (o.result == ImportResult::Imported)
				imported.push_back(std::format("{} on {}", o.player.empty() ? "Unknown player" : o.player, o.mapName));
			else if (o.result == ImportResult::Duplicate)
				duplicates++;
			else
			{
				if (rejected++ == 0)
					firstRejection = std::format("{}: {}", PathText(o.source.filename()), o.reason);
			}
			if (o.result != ImportResult::Imported && !o.destination.empty())
				rejectedToFolder++;
		}
		std::vector<std::string> parts;
		for (const auto& o : outcomes)
			if (o.result == ImportResult::Imported && !o.reason.empty()) parts.push_back(o.reason);
		if (!imported.empty())
		{
			std::string list;
			for (size_t i = 0; i < imported.size() && i < 3; i++)
				list += (i ? ", " : "") + imported[i];
			if (imported.size() > 3)
				list += std::format(" and {} more", imported.size() - 3);
			parts.push_back(std::format("Imported {} ({}).", Plural(imported.size(), "ghost", "ghosts"), list));
		}
		if (duplicates > 0)
			parts.push_back(std::format("{} already imported.", duplicates));
		if (rejected == 1)
			parts.push_back(std::format("1 rejected ({}).", firstRejection));
		else if (rejected > 1)
			parts.push_back(std::format("{} rejected.", rejected));
		if (rejectedToFolder > 0)
			parts.push_back("See inbox\\rejected for the reasons.");
		std::string text;
		for (const std::string& p : parts)
			text += (text.empty() ? "" : " ") + p;
		return text;
	}

	ExportOutcome ExportRun(const Library& library, const fs::path& runFile,
		const GhostKey& expected, std::string_view map, std::string_view stamp)
	{
		ExportOutcome outcome;
		// Hold a read lease through validation and publication to prevent path swaps.
		struct Lease
		{
			HANDLE file;
			~Lease() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
		} lease{ CreateFileW(runFile.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
			FILE_FLAG_OPEN_REPARSE_POINT, nullptr) };
		if (lease.file == INVALID_HANDLE_VALUE) return { false, "This run cannot be exported: could not open the recording. It may be missing or busy." };
		if (!expected.empty() && (stamp.empty() || FileStamp(runFile) != stamp))
			return { false, "Recording changed. Refresh runs and try again." };
		const bool partFile = IsPartFile(runFile);
		std::vector<std::uint8_t> bytes;
		const GhostRun run = partFile ? GhostRun{} : ReadGhostFile(runFile, true, bytes);
		const GhostCheck check = CheckGhost(run, partFile);
		if (!check.ok)
		{
			outcome.error = "This run cannot be exported: " + check.reason + ".";
			return outcome;
		}
		std::error_code ec;
		if (!expected.empty() && (check.mapName != map || KeyOf(run.header) != expected || FileStamp(runFile) != stamp))
			return { false, "Recording changed. Refresh runs and try again." };
		fs::create_directories(library.exports, ec);
		const fs::path dest = UniquePath(library.exports, ExportFileName(run.header));
		std::string error;
		if (!CopyAtomic(bytes, dest, error))
		{
			outcome.error = "Export failed: " + error + ".";
			return outcome;
		}
		outcome.ok = true;
		outcome.destination = dest;
		return outcome;
	}
}
