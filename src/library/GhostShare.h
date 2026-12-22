#pragma once

#include "record/GhostFile.h"
#include "third_party/nlohmann/json.hpp"

#include <atomic>
#include <compare>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// Stage 9d: sharing ghosts. Export a run as a .rlghost file, import other
// players' files through the Import button or the inbox folder.
//
// Pure logic: no GameWrapper, no hooks, no canvas, so it can be unit tested.
// The plugin side (buttons, opening the folder, rebuilding index.json, the
// run picker) calls these functions; it must not reimplement them.
//
// Folders under <BakkesMod data>/ringspp:
//   maps/<map-id>/runs/                   own runs (written by RunRecorder)
//   maps/<map-id>/imported/<player>/      imported ghosts, never deleted by retention
//   inbox/                                drop .rlghost files here to import
//   inbox/rejected/                       files that failed the checks, with a .txt reason
//   exports/                              files written for sharing
//
// Every path built from text in a file (map, player) goes through Utf8Path, so
// player names outside the ANSI code page survive.
namespace rings::library
{
	struct GhostKey
	{
		std::string player;
		std::string runId;
		auto operator<=>(const GhostKey&) const = default;
		bool empty() const { return runId.empty(); }
	};
	// The key of a run from its HEADER record. Empty runId if the header has none.
	GhostKey KeyOf(const nlohmann::json& header);

	// Volume, file index, size and last write time. Empty means unreadable.
	std::string FileStamp(const std::filesystem::path& path);
	bool Playable(const GhostRun& run, std::string_view map, const GhostKey& key);

	// --- Names --------------------------------------------------------------

	// The map folder name for a map display name. Same rule as RunRecorder::MapId
	// ("Neon Heights Rings" -> "neon-heights-rings"); the two must stay equal.
	std::string MapIdFor(std::string_view mapName);

	// A player name made safe as one Windows folder or file name part: no
	// <>:"/\|?* or control characters, no trailing dots or spaces, not a reserved
	// device name (CON, NUL, COM1 ...), at most 64 bytes cut on a UTF-8 boundary.
	// Empty or nothing left gives "Unknown player".
	std::string SafeName(std::string_view name);

	// A run time for a file name, without colons: 342.314 -> "5-42.31",
	// 3723.456 -> "1-02-03.46". Negative or not finite gives "0-00.00".
	std::string FileTime(double seconds);

	// The name an exported run gets, from its HEADER record:
	//   <Map>_<Player>_<time>_<run id>.rlghost      a completed run
	//   <Map>_<Player>_partial-L<n>_<run id>.rlghost a run that did not finish
	// Map has its spaces and symbols removed ("NeonHeightsRings").
	std::string ExportFileName(const nlohmann::json& header);

	// UTF-8 text to a path and back (std::filesystem uses the ANSI code page for
	// plain std::string on Windows).
	std::filesystem::path Utf8Path(std::string_view text);
	std::string PathText(const std::filesystem::path& path);

	// --- Checks -------------------------------------------------------------

	// Whether a run file can be shared: imported, or exported. Reads nothing
	// itself, so tests can build a GhostRun by hand.
	// Partial runs (not completed: reload, crash recovered on the next load) are
	// shared like any other. Only invalid files are refused:
	// unreadable, wrong format, cut short, no or wrong checksum, damaged chunks,
	// no header, map, run id, frames, totals, loadout or level table.
	// An empty level table is allowed. A .rlghost.part is a recording still
	// open, not yet checksummed: it becomes a .rlghost on the next game load.
	struct GhostCheck
	{
		bool ok = false;
		std::string reason;        // why not, in user-facing words, when !ok
		std::string mapName;       // header "map"
		std::string mapId;         // MapIdFor(mapName)
		std::string player;        // header "player"
		std::string playerFolder;  // SafeName(player)
		std::string runId;         // header "run_id"
	};
	// partFile: the file name ends in .rlghost.part (an unfinished recording).
	GhostCheck CheckGhost(const GhostRun& run, bool partFile);

	// Whether a ghost belongs to the loaded map. The fingerprint (Kismet variable
	// and object counts) says which map; the optional map file hash
	// indicates which version of it.
	enum class MapMatch
	{
		Same,       // fingerprint matches, hashes match or one is missing
		Updated,    // fingerprint matches, both hashes present and different: offer with a warning
		Different,  // fingerprint differs: do not offer on this map
		Unknown,    // the file or the loaded map has no fingerprint: fall back to the map name
	};
	MapMatch CompareMap(const nlohmann::json& header, int variables, int objects, std::string_view mapFileHash);

	// --- Folders ------------------------------------------------------------

	struct Library
	{
		std::filesystem::path maps, inbox, rejected, exports;
		// dataRoot is <BakkesMod data>/ringspp.
		static Library At(const std::filesystem::path& dataRoot);
		// Creates maps, inbox, inbox/rejected and exports. False if one could not be made.
		bool Ensure() const;
		std::filesystem::path MapFolder(std::string_view mapId) const;
	};

	// True if this map already has a run with the same run id from the same
	// player, in runs/ or anywhere under imported/.
	bool AlreadyHave(const Library& library, const GhostCheck& check);

	// --- Import -------------------------------------------------------------

	enum class ImportResult { Imported, Duplicate, Rejected };

	struct ImportOutcome
	{
		std::filesystem::path source;
		ImportResult result = ImportResult::Rejected;
		std::string reason;                   // for Duplicate and Rejected
		std::filesystem::path destination;    // the imported file, or where a rejected inbox file went
		std::string mapId;                    // the map folder to rebuild index.json for, when Imported
		std::string mapName, player;
	};

	// Imports one file into maps/<map-id>/imported/<player>/<date>_<run id>.rlghost.
	// The copy is written to a .tmp file first and renamed, so a crash never
	// leaves half a ghost in the library.
	// fromInbox true: the source is moved out of the inbox (to the library, or to
	// inbox/rejected with a <name>.txt reason; a duplicate also goes to rejected).
	// fromInbox false (Import button): the source is only read, never moved or changed.
	ImportOutcome ImportFile(const Library& library, const std::filesystem::path& source, bool fromInbox);

	// Imports every .rlghost and .rlghost.part file directly in the inbox (not
	// in inbox/rejected). Other files are left alone.
	std::vector<ImportOutcome> ImportInbox(const Library& library, const std::atomic_bool* stopping = nullptr);

	// The map folders that need index.json rebuilt after these imports, each once.
	std::vector<std::string> MapsToReindex(const std::vector<ImportOutcome>& outcomes);

	// One line for the settings window or a notification, e.g.
	// "Imported 2 ghosts (Alex on Neon Heights Rings, Sam on Ice Rings). 1 already imported. 1 rejected, see inbox\rejected."
	std::string Summary(const std::vector<ImportOutcome>& outcomes);

	// --- Export -------------------------------------------------------------

	struct ExportOutcome
	{
		bool ok = false;
		std::string error;
		std::filesystem::path destination;    // open its folder on success
	};

	// Checks the run file (finished, checksum good) and copies it, unchanged, to
	// exports/ExportFileName(header). An existing file of that name gets " (2)",
	// " (3)" ... before the extension. The run itself is never moved or changed.
	ExportOutcome ExportRun(const Library& library, const std::filesystem::path& runFile,
		const GhostKey& expected = {}, std::string_view map = {}, std::string_view stamp = {});
}
