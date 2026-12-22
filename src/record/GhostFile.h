#pragma once

#include "third_party/nlohmann/json.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// The .rlghost run file.
//
// Layout: the magic "RLGH", a uint16 format version, then records, each a uint8
// type, a uint32 payload length and the payload (little endian throughout):
//   1 HEADER    JSON: map, fingerprint, run id, player, loadout, and once the run
//               has ended its totals ("result")
//   2 CHUNK     uint32 first frame, uint32 frame count, uint32 raw size, then the
//               frames compressed (Windows Compression API, MSZIP). Frames are
//               stored column by column, each column delta encoded as zigzag varints.
//   3 EVENT     JSON marker: level_cleared (with that level's times and stats),
//               death, death_cancelled. "frame" is the number of frames recorded before it.
//   4 LEVELS    JSON level table, built from the level_cleared events
//   6 CHECKSUM  uint32 CRC-32 of every byte before this record
//
// While a run is being played it is written to <name>.rlghost.part: HEADER, then
// CHUNK and EVENT records as they come, one chunk a second. A crash keeps every
// record written. When the run ends, the file is rewritten as <name>.rlghost with
// the totals in the HEADER, the LEVELS table and the CHECKSUM.
namespace rings
{
	constexpr std::uint16_t kGhostFormatVersion = 1;
	constexpr int kFramesPerChunk = 120;

	// One physics tick. Units as the game gives them, quantised when saved:
	// location to 0.01 uu, velocity to 0.1 uu/s, angular velocity to 0.001 rad/s,
	// stick inputs to 1/127.
	struct GhostFrame
	{
		double time = 0.0;           // seconds since the run started (scored time)
		double pauseBefore = 0.0;    // stored as a pause event, outside the frame columns
		float location[3]{};
		int rotation[3]{};           // pitch, yaw, roll in Unreal units
		float velocity[3]{};
		float angularVelocity[3]{};
		float throttle = 0.f, steer = 0.f, pitch = 0.f, yaw = 0.f, roll = 0.f;
		std::uint8_t flags = 0;
	};
	namespace GhostFlag
	{
		constexpr std::uint8_t Jump = 1 << 0;
		constexpr std::uint8_t BoostHeld = 1 << 1;
		constexpr std::uint8_t Handbrake = 1 << 2;
		constexpr std::uint8_t OnGround = 1 << 3;
		constexpr std::uint8_t Supersonic = 1 << 4;
		constexpr std::uint8_t BoostActive = 1 << 5;
		constexpr std::uint8_t Frozen = 1 << 6;
		constexpr std::uint8_t CarReplaced = 1 << 7; // the game gave the player a new car object this tick
	}

	// Use the stored precision for motion only. Scoring and death detection
	// continue to use the original physics readings.
	void RoundMotionFrame(GhostFrame& frame);
	struct MotionInterval { double seconds, speed; };
	MotionInterval ActiveMotion(const GhostFrame& prev, const GhostFrame& frame, double teleport, bool& settling);

	enum class GhostRecord : std::uint8_t
	{
		Header = 1,
		Chunk = 2,
		Event = 3,
		Levels = 4,
		Checksum = 6,
	};

	// Encodes and compresses frames into a CHUNK payload. False if compression failed.
	bool EncodeChunk(const std::vector<GhostFrame>& frames, std::uint32_t firstFrame, std::vector<std::uint8_t>& payload);
	// One record as bytes: type, length, payload.
	std::vector<std::uint8_t> MakeRecord(GhostRecord type, const std::vector<std::uint8_t>& payload);
	std::vector<std::uint8_t> MakeJsonRecord(GhostRecord type, const nlohmann::json& value);
	std::vector<std::uint8_t> FileStart(); // magic and format version
	std::uint32_t Crc32(const std::uint8_t* data, size_t size, std::uint32_t crc = 0);

	// What a run file holds. A .part file, or one cut short, reads up to its last whole record.
	struct GhostRun
	{
		bool ok = false;            // the file starts with a known magic and version
		std::string error;
		std::uint16_t version = 0;
		nlohmann::json header;
		nlohmann::json levels;      // from the LEVELS record, null in a .part file
		std::vector<nlohmann::json> events;
		std::vector<GhostFrame> frames;
		int chunks = 0;
		int badChunks = 0;          // chunks that could not be decompressed
		bool hasChecksum = false;
		bool checksumOk = false;
		bool truncated = false;     // the file ends in the middle of a record
		std::uintmax_t fileSize = 0;
	};
	// withFrames false reads only the header, levels and events (fast, for the index).
	GhostRun ReadGhostFile(const std::filesystem::path& path, bool withFrames);
	// Finalization copies records from the same bytes that were parsed.
	GhostRun ReadGhostFile(const std::filesystem::path& path, bool withFrames, std::vector<std::uint8_t>& data);

	// Only the HEADER record (first record of every file), for listing runs quickly. Null if unreadable.
	nlohmann::json ReadGhostHeader(const std::filesystem::path& path);

	// The level table from the level_cleared events, for a file whose run ended
	// without one (crash) or when finishing a .part file.
	nlohmann::json LevelTable(const std::vector<nlohmann::json>& events);

	// Speed and boost stats worked out again from the frames, per level and for the
	// run, by the rules of levels.csv (brief section 10b): active time leaves out
	// ticks more than 0.1 s apart, respawn ticks (a jump further than the map's
	// teleport distance), frozen ticks and the car standing still after a respawn.
	struct GhostStats
	{
		int level = 0;              // 0 for the whole run
		double active = 0.0, supersonic = 0.0, boostHeld = 0.0, boostActive = 0.0, distance = 0.0, airborne = 0.0;
	};
	std::vector<GhostStats> RebuildStats(const GhostRun& run);
	// active_time, supersonic_pct, boost_held_pct, boost_active_pct, avg_speed_uus, avg_speed_kmh, airborne_pct
	std::string StatsText(const GhostStats& s);
}
