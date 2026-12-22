#include "pch.h"
#include "record/GhostFile.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <compressapi.h>
#pragma comment(lib, "Cabinet.lib")

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <map>

namespace rings
{
	namespace
	{
		constexpr char kMagic[4] = { 'R', 'L', 'G', 'H' };
		constexpr int kColumns = 19;
		constexpr double kMaxTickS = 0.1;      // as RunTracker
		constexpr double kSettledSpeed = 100.0;
		constexpr double kKmhPerUus = 0.036;

		void PutU32(std::vector<std::uint8_t>& out, std::uint32_t v)
		{
			for (int i = 0; i < 4; i++)
				out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
		}

		std::uint32_t GetU32(const std::uint8_t* p)
		{
			return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
		}

		void PutVarint(std::vector<std::uint8_t>& out, std::int64_t value)
		{
			std::uint64_t z = (static_cast<std::uint64_t>(value) << 1) ^ static_cast<std::uint64_t>(value >> 63);
			while (z >= 0x80)
			{
				out.push_back(static_cast<std::uint8_t>(z | 0x80));
				z >>= 7;
			}
			out.push_back(static_cast<std::uint8_t>(z));
		}

		bool GetVarint(const std::uint8_t*& p, const std::uint8_t* end, std::int64_t& value)
		{
			std::uint64_t z = 0;
			for (int shift = 0; shift < 64; shift += 7)
			{
				if (p >= end)
					return false;
				const std::uint8_t b = *p++;
				if (shift == 63 && b > 1)
					return false;
				z |= static_cast<std::uint64_t>(b & 0x7F) << shift;
				if (!(b & 0x80))
				{
					value = static_cast<std::int64_t>(z >> 1) ^ -static_cast<std::int64_t>(z & 1);
					return true;
				}
			}
			return false;
		}

		std::int64_t Q(double value, double scale)
		{
			return std::llround(value * scale);
		}

		// The columns of one frame, as saved.
		std::array<std::int64_t, kColumns> Columns(const GhostFrame& f)
		{
			return { Q(f.time, 1e6),
				Q(f.location[0], 100), Q(f.location[1], 100), Q(f.location[2], 100),
				f.rotation[0], f.rotation[1], f.rotation[2],
				Q(f.velocity[0], 10), Q(f.velocity[1], 10), Q(f.velocity[2], 10),
				Q(f.angularVelocity[0], 1000), Q(f.angularVelocity[1], 1000), Q(f.angularVelocity[2], 1000),
				Q(f.throttle, 127), Q(f.steer, 127), Q(f.pitch, 127), Q(f.yaw, 127), Q(f.roll, 127),
				f.flags };
		}

		GhostFrame FromColumns(const std::array<std::int64_t, kColumns>& c)
		{
			GhostFrame f;
			f.time = c[0] / 1e6;
			for (int i = 0; i < 3; i++)
			{
				f.location[i] = static_cast<float>(c[1 + i] / 100.0);
				f.rotation[i] = static_cast<int>(c[4 + i]);
				f.velocity[i] = static_cast<float>(c[7 + i] / 10.0);
				f.angularVelocity[i] = static_cast<float>(c[10 + i] / 1000.0);
			}
			f.throttle = static_cast<float>(c[13] / 127.0);
			f.steer = static_cast<float>(c[14] / 127.0);
			f.pitch = static_cast<float>(c[15] / 127.0);
			f.yaw = static_cast<float>(c[16] / 127.0);
			f.roll = static_cast<float>(c[17] / 127.0);
			f.flags = static_cast<std::uint8_t>(c[18]);
			return f;
		}

		// Normal chunks contain 120 frames. Allow older larger batches, but bound
		// both the decompression buffer and the column table before allocating.
		constexpr size_t maxChunkFrames = 4096;
		constexpr size_t maxRaw = maxChunkFrames * kColumns * 10;
		constexpr size_t scratch = maxRaw + maxChunkFrames * sizeof(std::array<std::int64_t, kColumns>);
		constexpr size_t budget = 192ULL * 1024 * 1024;
		constexpr size_t headerLimit = 1024 * 1024;

		// Charge JSON strings and structural elements before building the DOM.
		// Ignore quoted punctuation and reject excessive nesting before parsing.
		bool ChargeJson(const std::uint8_t* data, size_t length, size_t& remaining)
		{
			if (length > 4 * headerLimit) return false;
			size_t charge = 256 + 4 * length;
			bool quoted = false;
			int depth = 0;
			for (size_t i = 0; i < length; ++i)
			{
				const auto c = data[i];
				if (quoted && c == '\\') { ++i; continue; }
				if (c == '"') { quoted = !quoted; continue; }
				if (quoted) continue;
				if (c == '{' || c == '[')
				{
					if (++depth > 64) return false;
					charge += 256;
				}
				if (c == '}' || c == ']') --depth;
				if (c == ',' || c == ':') charge += 192;
			}
			if (charge > remaining) return false;
			remaining -= charge;
			return true;
		}

		bool DecodeChunk(const std::uint8_t* p, size_t size, std::vector<GhostFrame>& frames)
		{
			if (size < 12)
				return false;
			const std::uint32_t count = GetU32(p + 4);
			const std::uint32_t rawSize = GetU32(p + 8);
			// Each of the 19 signed varints occupies between one and ten bytes.
			if (GetU32(p) != frames.size() || count == 0 || count > maxChunkFrames || rawSize > maxRaw ||
				count > rawSize / kColumns || rawSize > 10ULL * kColumns * count)
				return false;
			std::vector<std::uint8_t> raw(rawSize);
			DECOMPRESSOR_HANDLE handle = nullptr;
			if (!CreateDecompressor(COMPRESS_ALGORITHM_MSZIP, nullptr, &handle))
				return false;
			SIZE_T got = 0;
			const BOOL ok = Decompress(handle, p + 12, size - 12, raw.data(), raw.size(), &got);
			CloseDecompressor(handle);
			if (!ok || got != rawSize)
				return false;

			std::vector<std::array<std::int64_t, kColumns>> values(count);
			const std::uint8_t* q = raw.data();
			const std::uint8_t* end = raw.data() + raw.size();
			for (int c = 0; c < kColumns; c++)
			{
				std::int64_t prev = 0;
				for (std::uint32_t i = 0; i < count; i++)
				{
					std::int64_t delta = 0;
					if (!GetVarint(q, end, delta))
						return false;
					if ((delta > 0 && prev > INT64_MAX - delta) || (delta < 0 && prev < INT64_MIN - delta))
						return false;
					prev += delta;
					values[i][c] = prev;
				}
			}
			if (q != end)
				return false;
			for (const auto& v : values)
				frames.push_back(FromColumns(v));
			return true;
		}

		double Distance(const GhostFrame& a, const GhostFrame& b)
		{
			const double dx = a.location[0] - b.location[0], dy = a.location[1] - b.location[1], dz = a.location[2] - b.location[2];
			return std::sqrt(dx * dx + dy * dy + dz * dz);
		}

		std::string Pct(double part, double whole)
		{
			return whole > 0.0 ? std::format("{:.1f}", 100.0 * part / whole) : std::string();
		}
	}

	void RoundMotionFrame(GhostFrame& f)
	{
		f.time = Q(f.time, 1e6) / 1e6;
		for (int i = 0; i < 3; ++i)
		{
			f.location[i] = static_cast<float>(Q(f.location[i], 100) / 100.);
			f.velocity[i] = static_cast<float>(Q(f.velocity[i], 10) / 10.);
		}
	}

	MotionInterval ActiveMotion(const GhostFrame& prev, const GhostFrame& f, double teleport, bool& settling)
	{
		if (f.flags & GhostFlag::CarReplaced) return {};
		const double dt = f.time - prev.time - f.pauseBefore;
		const bool teleported = dt > 0.0 && Distance(f, prev) > teleport;
		const double speed = std::sqrt(f.velocity[0] * f.velocity[0] + f.velocity[1] * f.velocity[1] + f.velocity[2] * f.velocity[2]);
		if (teleported) settling = true;
		else if (settling && speed >= kSettledSpeed) settling = false;
		if (settling || (f.flags & GhostFlag::Frozen) || dt <= 0.0 || dt > kMaxTickS) return {};
		return { dt, speed };
	}

	std::uint32_t Crc32(const std::uint8_t* data, size_t size, std::uint32_t crc)
	{
		static const auto table = []
			{
				std::array<std::uint32_t, 256> t{};
				for (std::uint32_t i = 0; i < 256; i++)
				{
					std::uint32_t c = i;
					for (int k = 0; k < 8; k++)
						c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
					t[i] = c;
				}
				return t;
			}();
		crc = ~crc;
		for (size_t i = 0; i < size; i++)
			crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
		return ~crc;
	}

	std::vector<std::uint8_t> FileStart()
	{
		std::vector<std::uint8_t> out(kMagic, kMagic + 4);
		out.push_back(static_cast<std::uint8_t>(kGhostFormatVersion));
		out.push_back(static_cast<std::uint8_t>(kGhostFormatVersion >> 8));
		return out;
	}

	std::vector<std::uint8_t> MakeRecord(GhostRecord type, const std::vector<std::uint8_t>& payload)
	{
		std::vector<std::uint8_t> out;
		out.reserve(payload.size() + 5);
		out.push_back(static_cast<std::uint8_t>(type));
		PutU32(out, static_cast<std::uint32_t>(payload.size()));
		out.insert(out.end(), payload.begin(), payload.end());
		return out;
	}

	std::vector<std::uint8_t> MakeJsonRecord(GhostRecord type, const nlohmann::json& value)
	{
		const std::string text = value.dump();
		return MakeRecord(type, std::vector<std::uint8_t>(text.begin(), text.end()));
	}

	bool EncodeChunk(const std::vector<GhostFrame>& frames, std::uint32_t firstFrame, std::vector<std::uint8_t>& payload)
	{
		std::vector<std::array<std::int64_t, kColumns>> values;
		values.reserve(frames.size());
		for (const GhostFrame& f : frames)
			values.push_back(Columns(f));
		std::vector<std::uint8_t> raw;
		raw.reserve(frames.size() * kColumns * 2);
		for (int c = 0; c < kColumns; c++)
		{
			std::int64_t prev = 0;
			for (const auto& v : values)
			{
				PutVarint(raw, v[c] - prev);
				prev = v[c];
			}
		}

		COMPRESSOR_HANDLE handle = nullptr;
		if (!CreateCompressor(COMPRESS_ALGORITHM_MSZIP, nullptr, &handle))
			return false;
		SIZE_T needed = 0;
		Compress(handle, raw.data(), raw.size(), nullptr, 0, &needed);
		std::vector<std::uint8_t> packed(needed > 0 ? needed : raw.size() + 1024);
		SIZE_T written = 0;
		const BOOL ok = Compress(handle, raw.data(), raw.size(), packed.data(), packed.size(), &written);
		CloseCompressor(handle);
		if (!ok)
			return false;

		payload.clear();
		PutU32(payload, firstFrame);
		PutU32(payload, static_cast<std::uint32_t>(frames.size()));
		PutU32(payload, static_cast<std::uint32_t>(raw.size()));
		payload.insert(payload.end(), packed.begin(), packed.begin() + static_cast<std::ptrdiff_t>(written));
		return true;
	}

	GhostRun ReadGhostFile(const std::filesystem::path& path, bool withFrames)
	{
		std::vector<std::uint8_t> data;
		return ReadGhostFile(path, withFrames, data);
	}

	GhostRun ReadGhostFile(const std::filesystem::path& path, bool withFrames, std::vector<std::uint8_t>& data)
	try
	{
		GhostRun run;
		std::vector<std::uint8_t>().swap(data);
		std::ifstream in(path, std::ios::binary | std::ios::ate);
		if (!in.is_open())
		{
			run.error = "could not open the file";
			return run;
		}
		const std::streamoff size = in.tellg();
		if (size < 0 || !in.seekg(0))
		{
			run.error = "could not determine the file size";
			return run;
		}
		// Finalization also builds a second copy of the encoded records.
		const size_t copies = withFrames ? 1 : 2;
		if (size > 256LL * 1024 * 1024)
		{
			run.error = "the recording exceeds the 256 MiB file limit";
			return run;
		}
		if (size > static_cast<std::streamoff>((budget - scratch) / copies))
		{
			run.error = "the recording exceeds the decoding memory budget";
			return run;
		}
		run.fileSize = size;
		size_t remaining = budget - scratch - copies * static_cast<size_t>(size);
		data.reserve(static_cast<size_t>(size));
		while (data.size() < run.fileSize)
		{
			const size_t offset = data.size();
			const size_t bytes = std::min<size_t>(1024 * 1024, run.fileSize - offset);
			data.resize(offset + bytes);
			if (!in.read(reinterpret_cast<char*>(data.data() + offset), bytes))
			{
				run.error = "could not read the entire file";
				return run;
			}
		}
		if (data.size() < 6 || std::memcmp(data.data(), kMagic, 4) != 0)
		{
			run.error = "not a .rlghost file";
			return run;
		}
		run.version = static_cast<std::uint16_t>(data[4] | (data[5] << 8));
		if (run.version != kGhostFormatVersion)
		{
			run.error = std::format("format version {} is not supported (this plugin reads {})", run.version, kGhostFormatVersion);
			return run;
		}
		// Preflight whole records only. A crash may leave a partial final record.
		// Reserve frames once to avoid retaining two large buffers during growth.
		size_t frames = 0;
		for (size_t at = 6; at + 5 <= data.size(); )
		{
			const auto kind = static_cast<GhostRecord>(data[at]);
			const size_t length = GetU32(&data[at + 1]);
			at += 5;
			if (length > data.size() - at) break;
			const auto* payload = data.data() + at;
			if (kind == GhostRecord::Chunk && length >= 12)
			{
				const size_t count = GetU32(payload + 4);
				if (count > maxChunkFrames || GetU32(payload + 8) > maxRaw ||
					count > remaining / sizeof(GhostFrame))
				{
					run.error = "the recording exceeds the chunk or total frame limit";
					return run;
				}
				frames += count;
				remaining -= count * sizeof(GhostFrame);
			}
			if (kind == GhostRecord::Header || kind == GhostRecord::Event || kind == GhostRecord::Levels)
			{
				if ((kind == GhostRecord::Header && length > headerLimit) || !ChargeJson(payload, length, remaining))
				{
					run.error = "recording metadata exceeds the decoding budget";
					return run;
				}
			}
			at += length;
		}
		if (withFrames) run.frames.reserve(frames);
		run.ok = true;

		size_t pos = 6;
		while (pos < data.size())
		{
			if (pos + 5 > data.size())
			{
				run.truncated = true;
				break;
			}
			const auto type = static_cast<GhostRecord>(data[pos]);
			const std::uint32_t length = GetU32(&data[pos + 1]);
			if (pos + 5 + length > data.size())
			{
				run.truncated = true;
				break;
			}
			const std::uint8_t* payload = data.data() + pos + 5;
			const auto json = [&]() { return nlohmann::json::parse(payload, payload + length, nullptr, false); };
			switch (type)
			{
			case GhostRecord::Header:
				if (pos != 6 || length > headerLimit)
				{
					run.ok = false;
					run.error = "invalid recording header";
					return run;
				}
				run.header = json();
				break;
			case GhostRecord::Levels: run.levels = json(); break;
			case GhostRecord::Event: run.events.push_back(json()); break;
			case GhostRecord::Chunk:
				run.chunks++;
				if (withFrames && !DecodeChunk(payload, length, run.frames))
					run.badChunks++;
				break;
			case GhostRecord::Checksum:
				run.checksumOk = !run.hasChecksum && length == 4 && pos + 9 == data.size()
					&& GetU32(payload) == Crc32(data.data(), pos);
				run.hasChecksum = true;
				break;
			default: break; // a newer record type: skipped
			}
			pos += 5 + length;
		}
		if (withFrames && !run.badChunks)
		{
			for (const auto& e : run.events)
			{
				if (!e.is_object() || !e.contains("kind") || e["kind"] != "pause" ||
					!e.contains("frame") || !e["frame"].is_number_unsigned() ||
					!e.contains("seconds") || !e["seconds"].is_number())
					continue;
				const size_t i = e["frame"].get<size_t>();
				const double pause = e["seconds"].get<double>();
				if (i >= run.frames.size() || !(pause > 0.0))
					continue;
				const double previous = i ? run.frames[i - 1].time : 0.0;
				if (pause <= run.frames[i].time - previous + 0.000001)
					run.frames[i].pauseBefore = pause;
			}
		}
		return run;
	}
	catch (const std::bad_alloc&)
	{
		std::vector<std::uint8_t>().swap(data);
		GhostRun failed;
		failed.error = "insufficient memory for recording";
		return failed;
	}

	nlohmann::json ReadGhostHeader(const std::filesystem::path& path)
	{
		std::ifstream in(path, std::ios::binary);
		std::uint8_t start[11];
		if (!in.read(reinterpret_cast<char*>(start), sizeof(start)) || std::memcmp(start, kMagic, 4) != 0
			|| start[6] != static_cast<std::uint8_t>(GhostRecord::Header))
			return nullptr;
		const std::uint32_t length = GetU32(start + 7);
		if (length > headerLimit)
			return nullptr;
		std::string text(length, '\0');
		if (!in.read(text.data(), length))
			return nullptr;
		size_t allowance = 16 * headerLimit;
		if (!ChargeJson(reinterpret_cast<const std::uint8_t*>(text.data()), text.size(), allowance)) return nullptr;
		return nlohmann::json::parse(text, nullptr, false);
	}

	nlohmann::json LevelTable(const std::vector<nlohmann::json>& events)
	{
		nlohmann::json table = nlohmann::json::array();
		int startFrame = 0;
		for (const nlohmann::json& e : events)
		{
			if (!e.is_object() || e.value("kind", "") != "level_cleared")
				continue;
			nlohmann::json row = e;
			row.erase("kind");
			row["start_frame"] = startFrame;
			row["end_frame"] = e.value("frame", 0);
			row.erase("frame");
			startFrame = e.value("frame", 0);
			table.push_back(row);
		}
		return table;
	}

	std::vector<GhostStats> RebuildStats(const GhostRun& run)
	{
		// Level boundaries: frames before a level_cleared event's frame belong to that level.
		std::vector<std::pair<int, int>> ends; // frame index where the level ends, level
		int lastLevel = 0;
		for (const nlohmann::json& e : run.events)
			if (e.is_object() && e.value("kind", "") == "level_cleared")
			{
				lastLevel = e.value("level", 0);
				ends.emplace_back(e.value("frame", 0), lastLevel);
			}
		const double teleport = run.header.is_object()
			? run.header.value(nlohmann::json::json_pointer("/recording/teleport_min_distance"), 1500.0) : 1500.0;

		// A trigger can fall between physics ticks. New recordings include
		// the preceding position so the first sample can cover time from zero.
		GhostFrame start;
		const auto position = run.header.is_object()
			? run.header.value(nlohmann::json::json_pointer("/recording/previous_location"), nlohmann::json())
			: nlohmann::json();
		const bool hasStart = position.is_array() && position.size() == 3 &&
			position[0].is_number() && position[1].is_number() && position[2].is_number();
		if (hasStart)
			for (int axis = 0; axis < 3; ++axis)
				start.location[axis] = position[axis].get<float>();

		std::map<int, GhostStats> perLevel;
		GhostStats total;
		bool settling = false;
		size_t next = 0;
		for (size_t i = 0; i < run.frames.size(); i++)
		{
			while (next < ends.size() && static_cast<size_t>(ends[next].first) <= i)
				next++;
			const int level = next < ends.size() ? ends[next].second : lastLevel + 1;
			const GhostFrame& f = run.frames[i];
			if ((!i && !hasStart) || (f.flags & GhostFlag::CarReplaced))
				continue;
			const GhostFrame& prev = i ? run.frames[i - 1] : start;
			const auto [dt, speed] = ActiveMotion(prev, f, teleport, settling);
			if (dt <= 0.) continue;
			GhostStats& l = perLevel[level];
			l.level = level;
			for (GhostStats* s : { &l, &total })
			{
				s->active += dt;
				s->distance += speed * dt;
				if (f.flags & GhostFlag::Supersonic)
					s->supersonic += dt;
				if (f.flags & GhostFlag::BoostHeld)
					s->boostHeld += dt;
				if (f.flags & GhostFlag::BoostActive)
					s->boostActive += dt;
				if (!(f.flags & GhostFlag::OnGround))
					s->airborne += dt;
			}
		}
		std::vector<GhostStats> out;
		for (const auto& [level, s] : perLevel)
			out.push_back(s);
		out.push_back(total);
		return out;
	}

	std::string StatsText(const GhostStats& s)
	{
		if (s.active <= 0.0)
			return std::format("{:.3f},,,,,,", s.active);
		const double speed = s.distance / s.active;
		return std::format("{:.3f},{},{},{},{:.0f},{:.1f},{}", s.active, Pct(s.supersonic, s.active), Pct(s.boostHeld, s.active),
			Pct(s.boostActive, s.active), speed, speed * kKmhPerUus, Pct(s.airborne, s.active));
	}
}
