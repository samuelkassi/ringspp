#include "pch.h"
#include "FileText.h"
#include "run/CsvStore.h"
#include "third_party/nlohmann/json.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>

namespace rings::csv
{
	namespace fs = std::filesystem;
	namespace
	{
		// Source schemas are append-only. Older rows may omit entire trailing groups.
		constexpr const char* kLevelsFile = "levels.csv";
		constexpr const char* kRunEndsFile = "run_ends.csv";

		constexpr const char* kLevelsHeader =
			"run_id,date,run_start_time,map,mode,level,level_time,cumulative_time,level_deaths,cumulative_deaths,time_source,"
			"level_time_text,cumulative_time_text,air_time,air_roll_left_pct,air_roll_right_pct,"
			"active_time,supersonic_pct,boost_held_pct,boost_active_pct,avg_speed_uus,avg_speed_kmh,airborne_pct";
		constexpr const char* kRunEndsHeader =
			"run_id,date,run_start_time,map,mode,end_reason,completed,levels_reached,total_time,total_deaths,time_source,"
			"air_time,air_roll_left_pct,air_roll_right_pct,"
			"active_time,supersonic_pct,boost_held_pct,boost_active_pct,avg_speed_uus,avg_speed_kmh,airborne_pct";
		constexpr const char* kImportFile = "imported_runs.csv";
		constexpr const char* kImportHeader = "date,map,mode,total_time,deaths,completed,levels_reached,air_roll_label,notes";
		constexpr std::array files{ kLevelsFile, kRunEndsFile, kImportFile };
		std::string_view Header(std::string_view file)
		{
			if (file == kLevelsFile) return kLevelsHeader;
			if (file == kRunEndsFile) return kRunEndsHeader;
			if (file == kImportFile) return kImportHeader;
			throw std::runtime_error("Unknown CSV source");
		}

		bool Date(std::string_view s)
		{
			int y{}, m{}, d{};
			return s.size() == 10 && s[4] == '-' && s[7] == '-' &&
				Number(s.substr(0, 4), y) && y > 0 && Number(s.substr(5, 2), m) && Number(s.substr(8), d) &&
				std::chrono::year_month_day{ std::chrono::year(y), std::chrono::month(m), std::chrono::day(d) }.ok();
		}

		bool StartTime(std::string_view s)
		{
			int n{};
			return s.size() == 8 && s[2] == ':' && s[5] == ':' && Number(s.substr(0, 2), n) && n < 24 &&
				Number(s.substr(3, 2), n) && n < 60 && Number(s.substr(6), n) && n < 60;
		}

		bool Width(std::string_view file, size_t width)
		{
			if (file == kImportFile) return width >= 4 && width <= 9;
			if (file == kLevelsFile) return width == 11 || width == 13 || width == 16 || width == 23;
			return width == 11 || width == 14 || width == 21;
		}

		bool Valid(std::string_view file, const Row& f)
		{
			if (!Width(file, f.size())) return false;
			int n{};
			double d{};
			if (file == kImportFile)
				return Date(f[0]) && !f[1].empty() && Clock(f[3]) &&
					(f.size() <= 4 || f[4].empty() || Number(f[4], n)) &&
					(f.size() <= 5 || f[5].empty() || f[5] == "0" || f[5] == "1") &&
					(f.size() <= 6 || f[6].empty() || (Number(f[6], n) && n <= 1000));
			if (f[0].empty() || !Date(f[1]) || !StartTime(f[2]) || f[3].empty() || f[10].empty()) return false;
			const bool level = file == kLevelsFile;
			if (!Number(f[level ? 5 : 7], n) || n > 1000 || (n == 0 && (level || f[6] == "1"))) return false;
			if (level)
			{
				if (!Number(f[6], d) || !Number(f[7], d) || !Number(f[8], n)) return false;
			}
			else if ((f[6] != "0" && f[6] != "1") || !Number(f[8], d) || (f[6] == "1" && d == 0)) return false;
			if (!Number(f[9], n)) return false;
			const size_t air = level ? 13 : 11;
			for (size_t i = air; i < f.size(); ++i)
			{
				if (f[i].empty()) continue;
				if (!Number(f[i], d)) return false;
				const auto col = i - air;
				if ((col == 1 || col == 2 || (col >= 4 && col <= 6) || col == 9) && d > 100) return false;
			}
			return true;
		}

		std::string RowId(std::string_view file, const Row& row)
		{
			if (file == kRunEndsFile) return row[0];
			int level{};
			Number(row[5], level);
			return std::format("{}:{}", row[0], level);
		}

		bool SameAttempt(const Row& a, const Row& b)
		{
			return std::equal(a.begin() + 1, a.begin() + 5, b.begin() + 1) && a[10] == b[10];
		}

		void CheckIdentity(const History& history)
		{
			std::map<std::string, const Row*> identities;
			for (const auto* rows : { &history.levels, &history.ends })
			{
				size_t line = 1;
				for (const auto& row : *rows)
				{
					++line;
					const auto [it, inserted] = identities.emplace(row[0], &row);
					const auto& first = *it->second;
					if (!inserted && !SameAttempt(row, first))
						throw std::runtime_error(std::format("{} record {} conflicts with attempt {}",
							rows == &history.levels ? kLevelsFile : kRunEndsFile, line, row[0]));
				}
			}
		}
	}

	Rows Parse(std::string_view file, std::string_view bytes)
	{
		const auto expected = Header(file);
		if (bytes.starts_with("\xef\xbb\xbf")) bytes.remove_prefix(3);
		size_t line = 1, start = 1;
		auto fail = [&](std::string_view why) {
			throw std::runtime_error(std::format("{} line {}: {}", file, start, why));
		};
		auto first = bytes.substr(0, bytes.find('\n'));
		if (first.ends_with('\r')) first.remove_suffix(1);
		if (!Width(file, 1 + std::count(first.begin(), first.end(), ',')) ||
			(first != expected && (!expected.starts_with(first) || expected[first.size()] != ',')))
			fail("missing or unsupported header");
		Rows rows;
		std::set<std::string> seen;
		const auto newline = bytes.find('\n');
		if (newline == bytes.npos) return rows;
		bytes.remove_prefix(newline + 1);
		start = line = 2;
		Row row(1);
		bool quoted = false, closed = false;
		for (size_t i = 0; i <= bytes.size(); ++i)
		{
			const char c = i == bytes.size() ? '\n' : bytes[i];
			if (!c) fail("unexpected zero byte");
			if (quoted)
			{
				if (i == bytes.size()) fail("unterminated quoted field");
				if (c == '"')
				{
					if (i + 1 < bytes.size() && bytes[i + 1] == '"') { row.back() += '"'; ++i; }
					else { quoted = false; closed = true; }
				}
				else { row.back() += c; if (c == '\n') ++line; }
				continue;
			}
			if (c == '\r' && i + 1 < bytes.size() && bytes[i + 1] == '\n') continue;
			if (c == '\n')
			{
				if (row.size() > 1 || !row.front().empty() || closed)
				{
					if (!Valid(file, row)) fail("invalid fields or column count");
					if (file != kImportFile && !seen.insert(RowId(file, row)).second) fail("duplicate attempt or level");
					rows.push_back(std::move(row));
				}
				row = Row(1);
				closed = false;
				start = ++line;
			}
			else if (c == ',') { row.emplace_back(); closed = false; }
			else if (closed || c == '\r') fail("unexpected character after field");
			else if (c == '"')
			{
				if (!row.back().empty()) fail("unexpected quote");
				quoted = true;
			}
			else row.back() += c;
		}
		return rows;
	}

	std::string AttemptId(const std::string& localSecond)
	{
		GUID id{};
		if (FAILED(CoCreateGuid(&id))) throw std::runtime_error("Could not allocate a run ID");
		const auto ticks = std::chrono::system_clock::now().time_since_epoch().count();
		return std::format("{}-{:016x}{:08x}{:04x}{:04x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
			localSecond, ticks, id.Data1, id.Data2, id.Data3, id.Data4[0], id.Data4[1], id.Data4[2],
			id.Data4[3], id.Data4[4], id.Data4[5], id.Data4[6], id.Data4[7]);
	}

	namespace
	{
		struct Handle
		{
			HANDLE h;
			~Handle() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
		};

		std::string Read(const fs::path& path)
		{
			std::ifstream in(path, std::ios::binary | std::ios::ate);
			const auto length = in.tellg();
			if (!in || length < 0) throw std::runtime_error("Cannot read " + rings::text::Path(path.filename()));
			std::string data(static_cast<size_t>(length), '\0');
			in.seekg(0);
			if (!in.read(data.data(), length)) throw std::runtime_error("Incomplete read of " + rings::text::Path(path.filename()));
			return data;
		}

		void Write(HANDLE h, std::string_view data)
		{
			if (h == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot open file for writing");
			DWORD written{};
			if (data.size() > MAXDWORD || !WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) ||
				written != data.size() || !FlushFileBuffers(h)) throw std::runtime_error("Could not flush the complete write");
		}

		fs::path Unique(const fs::path& file, const char* suffix)
		{
			auto name = file;
			name += AttemptId(suffix);
			return name;
		}

		void RequireFolder(const fs::path& folder)
		{
			if (!folder.is_absolute()) throw std::runtime_error("Choose an absolute CSV folder");
		}
	}

	void Publish(const fs::path& path, std::string_view bytes, bool replace)
	{
		RequireFolder(path.parent_path());
		const auto tmp = Unique(path, ".tmp-");
		Handle staged{ CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr) };
		if (staged.h == INVALID_HANDLE_VALUE) throw std::runtime_error("Could not stage " + rings::text::Path(path.filename()));
		try
		{
			Write(staged.h, bytes);
			CloseHandle(staged.h);
			staged.h = INVALID_HANDLE_VALUE;
			if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0)))
				throw std::runtime_error("Could not publish " + rings::text::Path(path.filename()));
		}
		catch (...)
		{
			if (staged.h != INVALID_HANDLE_VALUE) CloseHandle(staged.h);
			staged.h = INVALID_HANDLE_VALUE;
			DeleteFileW(tmp.c_str());
			throw;
		}
	}

	History ReadHistory(const fs::path& folder)
	{
		RequireFolder(folder);
		auto read = [&](const char* file) {
			return fs::exists(folder / file) ? Parse(file, Read(folder / file)) : Rows{};
		};
		History result{ read(kLevelsFile), read(kRunEndsFile), read(kImportFile) };
		CheckIdentity(result);
		return result;
	}

	void SwitchFolder(const fs::path& source, const fs::path& destination)
	{
		RequireFolder(destination);
		fs::create_directories(destination);
		Handle probe{ CreateFileW(Unique(destination / "ringspp", ".probe-").c_str(), GENERIC_WRITE | DELETE,
			0, nullptr, CREATE_NEW, FILE_FLAG_DELETE_ON_CLOSE, nullptr) };
		if (probe.h == INVALID_HANDLE_VALUE) throw std::runtime_error("Choose a writable CSV folder");
		if (source.empty() || fs::equivalent(source, destination))
		{
			if (fs::exists(destination / "runs.csv") && !fs::exists(destination / kLevelsFile) &&
				!fs::exists(destination / kRunEndsFile) && !fs::exists(destination / kImportFile))
				throw std::runtime_error("Cannot rebuild an isolated runs.csv without its sources");
			return;
		}
		ReadHistory(destination);
		const auto present = [&](const char* f) { return fs::exists(destination / f); };
		// A complete destination owns its history. Never supplement it from another folder.
		if (std::all_of(files.begin(), files.end(), present)) return;
		ReadHistory(source);
		std::map<std::string, std::string> copies;
		for (auto file : files)
		{
			if (fs::exists(source / file)) copies.emplace(file, Read(source / file));
			if (present(file) && (!copies.contains(file) || Read(destination / file) != copies.at(file)))
				throw std::runtime_error("Partial CSV history differs. Choose a clean or complete folder");
		}
		if (present("runs.csv") && (!fs::exists(source / "runs.csv") || Read(destination / "runs.csv") != Read(source / "runs.csv")))
			throw std::runtime_error("Unrelated runs.csv in an incomplete folder");
		for (const auto& [file, data] : copies)
		{
			if (!present(file.c_str())) Publish(destination / file, data, false);
			if (Read(destination / file) != data || Read(source / file) != data)
				throw std::runtime_error("CSV changed while copying " + file);
		}
		for (auto file : files)
			if (present(file) != copies.contains(file) || fs::exists(source / file) != copies.contains(file))
				throw std::runtime_error("CSV file list changed during migration");
		ReadHistory(destination);
	}

	void SavePending(const fs::path& journal, const fs::path& folder, const std::vector<Pending>& pending)
	{
		RequireFolder(folder);
		RequireFolder(journal.parent_path());
		fs::create_directories(journal.parent_path());
		auto rows = nlohmann::json::array();
		for (const auto& row : pending) rows.push_back({ row.file, row.line });
		const auto utf8 = folder.u8string();
		const nlohmann::json data = { { "version", 1 }, { "folder", std::string(utf8.begin(), utf8.end()) }, { "rows", rows } };
		Publish(journal, data.dump(), true);
	}

	void RestorePending(const fs::path& journal, fs::path& folder, std::vector<Pending>& pending)
	{
		RequireFolder(journal.parent_path());
		if (!fs::exists(journal)) return;
		const auto data = nlohmann::json::parse(Read(journal));
		if (data.at("version") != 1 || !data.at("rows").is_array()) throw std::runtime_error("Invalid CSV journal");
		const auto text = data.at("folder").get<std::string>();
		const fs::path original(std::u8string(text.begin(), text.end()));
		RequireFolder(original);
		std::vector<Pending> recovered;
		for (const auto& item : data.at("rows"))
		{
			if (!item.is_array() || item.size() != 2) throw std::runtime_error("Invalid journal entry");
			Pending row{ item.at(0).get<std::string>(), item.at(1).get<std::string>() };
			if ((row.file != kLevelsFile && row.file != kRunEndsFile) ||
				Parse(row.file, std::string(Header(row.file)) + "\n" + row.line).size() != 1)
				throw std::runtime_error("Invalid pending row");
			recovered.push_back(std::move(row));
		}
		if (!recovered.empty())
		{
			folder = original;
			pending = std::move(recovered);
		}
	}

	// Common case: the next clear belongs to the same attempt. Keep only
	// successfully validated bytes and keys for that attempt. Always reread
	// both files, including changes of the same length made outside the game.
	struct LevelPrefix
	{
		std::string levels, ends;
		Row identity;
		std::set<std::string> keys;

		bool Accepts(const Row& row, const std::string& key, const std::string& source,
			const std::string& peer) const
		{
			return !identity.empty() && identity[0] == row[0] && SameAttempt(identity, row) &&
				!keys.contains(key) && source == levels && peer == ends;
		}
	};

	void Commit(const fs::path& folder, const Pending& row)
	{
		RequireFolder(folder);
		if (row.file != kLevelsFile && row.file != kRunEndsFile) throw std::runtime_error("Unknown pending source");
		if (fs::exists(folder / kImportFile)) Parse(kImportFile, Read(folder / kImportFile));
		const auto path = folder / row.file;
		const std::string header(Header(row.file));
		const auto parsed = Parse(row.file, header + "\n" + row.line);
		if (parsed.size() != 1) throw std::runtime_error("Expected one pending row");
		const auto& wanted = parsed.front();
		const auto key = RowId(row.file, wanted);
		const bool exists = fs::exists(path);
		std::string bytes = exists ? Read(path) : header + "\r\n";
		const auto first = bytes.substr(0, bytes.find_first_of("\r\n"));
		const bool upgrade = first != header && first != "\xef\xbb\xbf" + header;
		// Only complete a torn last record when its attempt ID and all remaining
		// bytes match the pending row exactly. Never discard an uncertain suffix.
		const auto offset = bytes.rfind('\n') + 1;
		const std::string_view tail(bytes.data() + offset, bytes.size() - offset);
		const std::string full = row.line + "\r\n";
		const bool torn = offset && !tail.empty() && full.starts_with(tail) && tail != row.line &&
			tail.size() >= wanted[0].size() + 1;
		const bool level = row.file == kLevelsFile;
		const auto other = level ? kRunEndsFile : kLevelsFile;
		const bool hasPeer = fs::exists(folder / other);
		const auto peerBytes = hasPeer ? Read(folder / other) : std::string{};
		static thread_local LevelPrefix prefix;
		const bool cacheable = level && exists && (!hasPeer || !peerBytes.empty()) && !upgrade && !torn && bytes.ends_with('\n') &&
			bytes.size() + peerBytes.size() < 16 * 1024 * 1024;
		const bool reuse = cacheable && prefix.Accepts(wanted, key, bytes, peerBytes);
		if (!reuse)
		{
			prefix = {};
			auto rows = Parse(row.file, torn ? std::string_view(bytes).substr(0, offset) : std::string_view(bytes));
			for (const auto& old : rows)
			{
				if (RowId(row.file, old) != key) continue;
				if (old == wanted && !torn)
				{
					// A prior flush can fail after every byte has reached the OS cache.
					Handle existing{ CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
						OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr) };
					if (existing.h == INVALID_HANDLE_VALUE || Read(path) != bytes || !FlushFileBuffers(existing.h))
						throw std::runtime_error("Cannot confirm previous write to " + row.file);
					return;
				}
				throw std::runtime_error(row.file + " already contains a conflicting row for " + key);
			}
			rows.push_back(wanted);
			Rows peers;
			if (hasPeer) peers = Parse(other, peerBytes);
			if (cacheable)
				for (const auto& old : rows)
					if (old[0] == wanted[0]) prefix.keys.insert(RowId(row.file, old));
			CheckIdentity(level ? History{ std::move(rows), std::move(peers), {} } : History{ std::move(peers), std::move(rows), {} });
		}
		std::string addition = torn ? full.substr(tail.size()) : (bytes.ends_with('\n') ? "" : "\r\n") + full;
		if (!exists) { Publish(path, bytes + addition, false); return; }
		if (upgrade || torn)
		{
			Publish(Unique(path, ".bak-"), bytes, false);
			if (Read(path) != bytes) throw std::runtime_error("CSV changed while backing up");
			if (upgrade) bytes.replace(0, first.size(), first.starts_with("\xef\xbb\xbf") ? "\xef\xbb\xbf" + header : header);
			Publish(path, bytes + addition, true);
			return;
		}
		Handle out{ CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr) };
		if (out.h == INVALID_HANDLE_VALUE || Read(path) != bytes || !SetFilePointerEx(out.h, {}, nullptr, FILE_END))
			throw std::runtime_error(row.file + " is locked or changed");
		Write(out.h, addition);
		if (cacheable)
		{
			if (!reuse)
			{
				prefix.ends = peerBytes;
				prefix.levels = std::move(bytes);
				prefix.identity = wanted;
			}
			prefix.keys.insert(key);
			prefix.levels += addition;
		}
	}
}
