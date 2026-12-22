#pragma once

#include "library/GhostShare.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Stage 9e: rename and delete ghosts from the run picker.
//
// Pure logic: no GameWrapper, no hooks, no canvas, so it can be unit tested.
// The run picker, the nametag and the confirmation popup call these functions;
// they must not reimplement them. Paths and UTF-8 helpers come from GhostShare.h.
//
// Names live in maps/<map-id>/names.json, NOT index.json: index.json is rebuilt
// from the run files and may be deleted, so a name kept there would be lost.
// names.json is never rebuilt; it is the only copy.
// A ghost is identified by its player and run id (the header fields), not its
// file name, so a name survives the file being moved, imported or re-exported,
// and an imported run never clashes with one of yours that has the same run id.
//
// names.json:
//   { "note": "...", "names": [ { "player": "Player", "run_id": "20000101-000000", "name": "Clean PB" } ] }
namespace rings::library
{
	// A name as typed, made safe to show and store: control characters removed,
	// runs of spaces collapsed, trimmed, at most 40 bytes cut on a UTF-8 boundary.
	// Empty means "no custom name" (rename back to the default label).
	std::string CleanDisplayName(std::string_view name);

	class GhostNames
	{
	public:
		// Reads mapFolder/names.json. Missing gives an empty list. An unreadable
		// file also gives an empty list, and Save keeps a copy of it as
		// names.json.bad before writing, so nothing is lost.
		static GhostNames Load(const std::filesystem::path& mapFolder);

		std::optional<std::string> Get(const GhostKey& key) const;
		// The custom name if there is one, else fallback (the picker's own label, or the player name on the nametag).
		std::string Label(const GhostKey& key, std::string_view fallback) const;
		// Sets the cleaned name; a name that cleans to empty removes the entry.
		// Returns true if anything changed.
		bool Set(const GhostKey& key, std::string_view name);
		bool Remove(const GhostKey& key);
		size_t Count() const { return entries.size(); }

		// Writes names.json through a .tmp file and a rename. False on failure (the old file is kept).
		bool Save() const;
		bool Uncertain(const GhostKey& key) const;

		const std::filesystem::path& File() const { return file; }

	private:
		struct Entry { GhostKey key; std::string name; };
		std::filesystem::path file;
		std::vector<Entry> entries;
		mutable bool unreadable = false;
		mutable std::string stamp;
		nlohmann::json document;
		nlohmann::json unknown = nlohmann::json::array();
	};

	struct RenameOutcome
	{
		bool ok = false;
		std::string error;
		std::string name;   // the name stored, empty when reset to default
	};
	// Load, Set, Save in one step. A key without a run id is refused.
	RenameOutcome RenameGhost(const std::filesystem::path& mapFolder, const GhostKey& key, std::string_view newName);

	// The confirmation text for the delete popup. label is what the picker shows for the run.
	std::string DeleteQuestion(std::string_view label);

	struct DeleteOutcome
	{
		bool ok = false;
		std::string error;
		GhostKey key;   // the deleted run, so the picker can fix its selection
	};
	// Deletes one ghost after the user confirmed:
	// - refuses anything but a .rlghost file inside mapFolder/runs or mapFolder/imported
	//   (never a .rlghost.part being recorded, never a file elsewhere);
	// - sends the file to the Windows Recycle Bin, so a wrong click can be undone,
	//   and fails rather than deleting permanently if that is not possible;
	// - removes its custom name from names.json.
	// Never touches levels.csv, runs.csv or any other CSV: the run stays in your
	// history and stats. The caller then rebuilds index.json and the picker.
	DeleteOutcome DeleteGhost(const std::filesystem::path& mapFolder, const std::filesystem::path& file,
		const GhostKey& expected = {}, std::string_view stamp = {}, std::string_view map = {});

	// The picker's selection after a delete: back to PB ("") if the deleted run
	// was selected, unchanged otherwise.
	std::string SelectionAfterDelete(const std::string& selected, const std::string& deletedId);

	GhostKey SelectionAfterDelete(const GhostKey& selected, const GhostKey& deleted);

	// PB choice over the runs that still have a file (BRIEF: fastest completed,
	// non-excluded run on that map). Imported ghosts never count, nor runs with no
	// positive finite time. eligible says whether a run id is non-excluded
	// (RunTracker::EligibleGhost). Ties go to the earlier run id. Empty if none:
	// after deleting the PB ghost this gives the next best run with a file.
	struct PbCandidate
	{
		std::string id;
		double totalTime = 0.0;
		bool completed = false;
		bool imported = false;
	};
	constexpr bool MayPrune(int mode, int last, size_t newer, bool completeHistory, bool protectedRun, bool fastest)
	{
		if (!completeHistory || protectedRun || fastest) return false;
		return mode == 2 || (mode == 1 && last > 0 && newer >= static_cast<size_t>(last));
	}

	std::string PickPb(const std::vector<PbCandidate>& runs, const std::function<bool(const std::string&)>& eligible);
}
