#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

// Carries a Rings Logger install over to Rings ++ (renamed in 0.6.0). Nothing of
// the old install is moved or deleted: the old data folder stays as it was.
namespace rings
{
	struct FolderCopyResult
	{
		int copied = 0;                   // files copied
		int skipped = 0;                  // files the new folder already had
		std::vector<std::string> errors;  // one line per file that could not be copied
	};

	// Copies every file under `from` into `to`, keeping subfolders. A file that
	// already exists in `to` is left as it is.
	FolderCopyResult CopyFolderContents(const std::filesystem::path& from, const std::filesystem::path& to);

	// Saved cvar values from a BakkesMod config.cfg (lines like: name "value" //description)
	// whose names start with `prefix`. Values are unescaped as BakkesMod writes them.
	std::map<std::string, std::string> ReadSavedCvars(const std::filesystem::path& configFile, const std::string& prefix);

	// A path setting written by BakkesMod can come back with doubled backslashes.
	// Collapses runs of backslashes to one, keeping a leading \\ (network path).
	std::string NormalisePathValue(const std::string& value);

	// Replaces "plugin load <oldName>" in plugins.cfg with "plugin load <newName>"
	// (or removes it if newName is already listed), after backing the file up.
	// Returns false when nothing needed changing or the file could not be changed.
	bool ReplacePluginInPluginsCfg(const std::filesystem::path& pluginsCfg, const std::string& oldName,
		const std::string& newName, std::string& message);
}
