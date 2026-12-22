#include "pch.h"
#include "FileText.h"
#include <sstream>
#include "ringspp.h"

#include "bakkesmod/wrappers/includes.h"
#include "Migration.h"
#include "ghost/GhostPlayback.h"
#include "run/Fingerprint.h"
#include "third_party/nlohmann/json.hpp"

#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>

// The SDK publishes __FILE__ in PluginInfo. Keep the source name
// independent of the developer's checkout, including direct IDE builds.
#pragma push_macro("BAKKESMOD_STANDARD_PLUGIN_STUFF")
#undef BAKKESMOD_STANDARD_PLUGIN_STUFF
#define BAKKESMOD_STANDARD_PLUGIN_STUFF BAKKESMOD_PLUGIN_API_VERSION, "ringspp.cpp"
BAKKESMOD_PLUGIN(ringspp, "Rings ++", RINGSPP_DISPLAY_VERSION, PLUGINTYPE_FREEPLAY)
#pragma pop_macro("BAKKESMOD_STANDARD_PLUGIN_STUFF")

std::shared_ptr<CVarManagerWrapper> _globalCvarManager;

namespace
{
	constexpr const char* kDataFolderName = "ringspp"; // Under the BakkesMod data folder.

	// Rings Logger, the name before 0.6.0.
	constexpr const char* kOldDataFolderName = "ringslogger";
	constexpr const char* kOldPluginName = "ringslogger";
	constexpr const char* kOldCvarPrefix = "rings_";
	constexpr const char* kCvarPrefix = "ringspp_";
	constexpr const char* kCarryOverFile = "carried_over_from_ringslogger.txt"; // written once the carry-over is done
	// Every setting Rings Logger saved, by name without the prefix.
	constexpr std::array kCarriedSettings = { "airroll_constant_pct", "csv_folder",
		"logging", "overlay", "overlay_size", "overlay_x", "overlay_y", "state_file" };
}

void ringspp::onLoad()
{
	_globalCvarManager = cvarManager;
	try { StartCarryOver(); } // before anything reads the data folder
	catch (const std::exception& e)
	{
		carryOverFailed = true;
		LOG("Rings ++: migration pending. {}", e.what());
	}

	cvarManager->registerCvar("ringspp_state_file", *stateFilePath,
		"Path of the switch_map state file that holds the name of the loaded map")
		.bindTo(stateFilePath);
	CarryOverSetting("state_file");

	recorder = std::make_unique<rings::RunRecorder>(gameWrapper, gameWrapper->GetDataFolder() / kDataFolderName / "maps", plugin_version);
	runTracker = std::make_unique<rings::RunTracker>(gameWrapper);
	runTracker->SetRecorder(recorder.get());
	runTracker->SetMapLabelSource([this]() { return MapLabel(); });
	cvarManager->registerCvar("ringspp_record", "1", "Record every run to a .rlghost run file", true, true, 0.f, true, 1.f)
		.bindTo(recorder->enabled);
	cvarManager->registerCvar("ringspp_player_name", "",
		"Player name saved in run files (empty: your Rocket League name)").bindTo(recorder->playerName);
	cvarManager->registerCvar("ringspp_ghost_keep", "0",
		"Run files to keep: 0 all, 1 PB and gold split runs plus the last N, 2 PB and gold split runs only", true, true, 0.f, true, 2.f)
		.bindTo(recorder->keepMode);
	cvarManager->getCvar("ringspp_ghost_keep")
		.addOnValueChanged([this](std::string, CVarWrapper) { if (recorder) recorder->InvalidateRetention(); });
	cvarManager->registerCvar("ringspp_ghost_keep_last", "20", "N for ringspp_ghost_keep 1", true, true, 1.f, true, 1000.f)
		.bindTo(recorder->keepLast);
	cvarManager->getCvar("ringspp_ghost_keep_last")
		.addOnValueChanged([this](std::string, CVarWrapper) { if (recorder) recorder->InvalidateRetention(); });
	LoadProfiles();
	const std::string defaultCsvFolder = rings::library::PathText(gameWrapper->GetDataFolder() / kDataFolderName);
	cvarManager->registerCvar("ringspp_csv_folder", defaultCsvFolder, "Folder for levels.csv, runs.csv and run_ends.csv")
		.addOnValueChanged([this](std::string, CVarWrapper cvar)
		{
			if (csvReady) runTracker->SetCsvFolder(rings::library::Utf8Path(cvar.getStringValue()));
			else if (csvStartupAttempted) StartCsvLogging();
		});
	CarryOverSetting("csv_folder");
	cvarManager->registerCvar("ringspp_logging", "1", "Log runs to CSV", true, true, 0.f, true, 1.f)
		.addOnValueChanged([this](std::string, CVarWrapper cvar) { runTracker->SetEnabled(cvar.getBoolValue()); });
	CarryOverSetting("logging");
	cvarManager->registerCvar("ringspp_airroll_constant_pct", "80",
		"Percent of air time one air roll direction must be held for the label Constant left or Constant right",
		true, true, 1.f, true, 100.f)
		.addOnValueChanged([this](std::string, CVarWrapper cvar) { runTracker->SetAirRollConstantPct(cvar.getFloatValue()); });
	CarryOverSetting("airroll_constant_pct");
	runTracker->SetAirRollConstantPct(cvarManager->getCvar("ringspp_airroll_constant_pct").getFloatValue());
	cvarManager->registerCvar("ringspp_split_compare", "0",
		"Splits compare against: 0 the PB run, 1 gold splits for the level split (best time on each level in any run "
		"that is not excluded; the cumulative split stays on the PB run), 2 the ghost being raced (the PB run when no ghost is loaded)",
		true, true, 0.f, true, 2.f)
		.addOnValueChanged([this](std::string, CVarWrapper cvar) { runTracker->SetSplitCompare(rings::SplitCompareFrom(cvar.getIntValue())); });
	// Up to 0.8 the only choice was ringspp_level_split_vs_gold (0 PB run, 1 gold).
	// Until config.cfg holds the new setting, take gold from the old one. The old
	// cvar is no longer registered, so BakkesMod drops it from config.cfg.
	{
		const auto saved = rings::ReadSavedCvars(gameWrapper->GetBakkesModPath() / "cfg" / "config.cfg", "ringspp_");
		const auto old = saved.find("ringspp_level_split_vs_gold");
		if (!saved.contains("ringspp_split_compare") && old != saved.end() && old->second == "1")
		{
			cvarManager->getCvar("ringspp_split_compare").setValue(1);
			LOG("Rings ++: carried the gold splits choice over to ringspp_split_compare.");
		}
	}
	runTracker->SetSplitCompare(rings::SplitCompareFrom(cvarManager->getCvar("ringspp_split_compare").getIntValue()));

	overlay.RegisterCvars(cvarManager);
	for (const char* name : { "overlay", "overlay_x", "overlay_y", "overlay_size" })
		CarryOverSetting(name);
	ghost = std::make_unique<rings::GhostPlayback>(gameWrapper, cvarManager, recorder.get(), runTracker.get());
	ApplySavedSettings();
	// BakkesMod may restore binds.cfg after plugin startup. Migrate only
	// the exact obsolete binding, once. Leave custom F5 actions untouched.
	gameWrapper->SetTimeout([manager = cvarManager, live = alive](GameWrapper*)
	{
		if (*live && manager->getBindStringForKey("F5") == "ringspp_reload_underpass")
			manager->removeBind("F5");
	}, 3.f);
	runTracker->BeginCapture(rings::library::Utf8Path(cvarManager->getCvar("ringspp_csv_folder").getStringValue()),
		gameWrapper->GetDataFolder() / kDataFolderName / "csv-pending.json");
	runTracker->SetEnabled(cvarManager->getCvar("ringspp_logging").getBoolValue());
	StopOldPlugin();
	PrepareNameFont();
	gameWrapper->RegisterDrawable([this, gate = callbacks, live = alive](CanvasWrapper canvas)
		{
			std::unique_lock lock(*gate, std::try_to_lock);
			if (!lock || !*live) return;
			if (!runTracker) return;
			const auto layout = overlay.Draw(canvas, runTracker->GetOverlayInfo());
			if (ghost)
				ghost->Draw(canvas, layout);
		});

	// Polls the Kismet variables, pause state and world time once per frame.
	gameWrapper->HookEvent("Function Engine.GameViewportClient.Tick",
		[this, gate = callbacks, live = alive](std::string)
		{
			std::lock_guard guard(*gate);
			if (!*live) return;
			if (waitingForOldLogger && cvarManager->getCvar(std::string(kOldCvarPrefix) + "logging").IsNull())
			{
				waitingForOldLogger = false;
				StartCsvLogging();
			}
			if (csvStartupAttempted && !csvReady && std::chrono::steady_clock::now() >= retryCsvAt)
				StartCsvLogging();
			ghost->BeforeTrackerFrame();
			runTracker->OnFrame();
			if (const auto previous = runTracker->TakeRejectedFolderFallback())
				cvarManager->getCvar("ringspp_csv_folder").setValue(rings::library::PathText(*previous));
			// Consume a dialog result even if the settings window has since closed.
			if (ghostPick->ready && !recorder->Sharing().busy)
			{
				std::lock_guard lock(ghostPick->mutex);
				recorder->Share(rings::RunRecorder::ShareAction::Import, rings::library::Utf8Path(ghostPick->path));
				ghostPick->ready = false;
			}
			std::vector<rings::RunRecorder::GhostTarget> deleted;
			if (recorder->Poll(deleted, runTracker->PlaybackMap()))
			{
				for (const auto& target : deleted) ghost->OnDeleted(target);
				ghost->Refresh();
			}
			ghost->OnFrame();
		});

	gameWrapper->HookEvent("Function TAGame.PlayerController_TA.PlayerResetTraining",
		[this, gate = callbacks, live = alive](std::string)
		{
			std::lock_guard guard(*gate);
			if (*live && runTracker) runTracker->OnTrainingReset();
			if (*live && ghost) ghost->OnReset();
		});

	gameWrapper->HookEventPost("Function TAGame.PlayerController_TA.PlayerResetTraining",
		[this, gate = callbacks, live = alive](std::string)
		{
			std::lock_guard guard(*gate);
			if (*live && ghost) ghost->AfterReset();
		});

	// Car position and roll input, once per physics tick.
	gameWrapper->HookEventWithCaller<CarWrapper>("Function TAGame.Car_TA.SetVehicleInput",
		[this, gate = callbacks, live = alive](CarWrapper car, void* params, std::string)
		{
			std::lock_guard guard(*gate);
			if (!*live) return;
			if (ghost->OnVehicleInput(car, params))
				return; // the ghost, not the player
			runTracker->OnPhysicsTick(car, static_cast<const ControllerInput*>(params));
		});

	// Map load and unload events. The unload ones tell the ghost and tracker to
	// leave, and stop reads of the old map's Kismet objects before they are freed.
	HookMapEvent("Function TAGame.LoadingScreen_TA.HandlePreLoadMap", true);
	HookMapEvent("Function TAGame.GameEvent_Soccar_TA.Destroyed", true);
	HookMapEvent("Function TAGame.LoadingScreen_TA.HandlePostLoadMap", false);

	LOG("Rings ++ {} loaded.", plugin_display_version);
}

void ringspp::onUnload()
{
	*alive = false; // a folder dialog still open must not touch the plugin
	gameWrapper->UnregisterDrawables();
	std::lock_guard guard(*callbacks);
	if (runTracker)
		runTracker->OnPluginUnload();
	if (ghost)
		ghost->Stop();
	ghost.reset();
	runTracker.reset();
	recorder.reset(); // waits for the run file to be finished
}

// First load after the rename: copy data\ringslogger into data\ringspp (the old
// folder is left as it is) and collect the old settings, from the running Rings
// Logger if it is loaded, else from what BakkesMod saved in config.cfg.
void ringspp::StartCarryOver()
{
	namespace fs = std::filesystem;
	const fs::path data = gameWrapper->GetDataFolder();
	std::error_code error;
	if (fs::exists(data / kDataFolderName / kCarryOverFile, error))
		return;
	carryingOver = true;

	if (error) { carryOverFailed = true; return; }
	// Preserve the old preference before pausing its writer for the copy.
	const auto oldLoggingName = std::string(kOldCvarPrefix) + "logging";
	auto oldLogging = cvarManager->getCvar(oldLoggingName);
	if (!oldLogging.IsNull())
	{
		oldSettings["logging"] = oldLogging.getStringValue();
		oldLogging.setValue(0);
		if (oldLogging.getBoolValue()) { carryOverFailed = true; return; }
	}
	const fs::path oldFolder = data / kOldDataFolderName;
	if (fs::exists(oldFolder, error))
	{
		if (!fs::is_directory(oldFolder, error)) { carryOverFailed = true; return; }
		// Do not merge the old logger's CSVs with an unrelated partial history.
		try { rings::csv::SwitchFolder(oldFolder, data / kDataFolderName); }
		catch (const std::exception& e)
		{
			LOG("Rings ++: carry-over pending. {}", e.what());
			carryOverFailed = true;
			return;
		}
		const rings::FolderCopyResult copy = rings::CopyFolderContents(oldFolder, data / kDataFolderName);
		carryOverLog.push_back(std::format("copied {} files from {} to {} ({} were already there). The old folder is left as it was.",
			copy.copied, rings::library::PathText(oldFolder), rings::library::PathText(data / kDataFolderName), copy.skipped));
		carryOverFailed = !copy.errors.empty();
		for (const std::string& e : copy.errors)
			carryOverLog.push_back("could not copy " + e);
	}

	if (error) carryOverFailed = true;
	const auto saved = rings::ReadSavedCvars(gameWrapper->GetBakkesModPath() / "cfg" / "config.cfg", kOldCvarPrefix);
	for (const char* name : kCarriedSettings)
	{
		if (oldSettings.contains(name)) continue;
		const std::string oldName = std::string(kOldCvarPrefix) + name;
		CVarWrapper live = cvarManager->getCvar(oldName);
		if (!live.IsNull())
			oldSettings[name] = live.getStringValue();
		else if (const auto it = saved.find(oldName); it != saved.end())
			oldSettings[name] = it->second;
	}
}

void ringspp::CarryOverSetting(const std::string& name)
{
	const auto it = oldSettings.find(name);
	if (it == oldSettings.end())
		return;
	CVarWrapper cvar = cvarManager->getCvar(kCvarPrefix + name);
	if (cvar.IsNull()) { carryOverFailed = true; return; }
	const std::string value = name == "csv_folder" || name == "state_file" ? rings::NormalisePathValue(it->second) : it->second;
	cvar.setValue(value);
	carryOverLog.push_back(std::format("{}{} = \"{}\" (from {}{})", kCvarPrefix, name, value, kOldCvarPrefix, name));
}

void ringspp::FinishCarryOver()
{
	if (!carryingOver)
		return;
	carryingOver = false;
	oldSettings.clear();

	namespace fs = std::filesystem;
	const fs::path folder = gameWrapper->GetDataFolder() / kDataFolderName;
	std::error_code error;
	fs::create_directories(folder, error);
	std::ostringstream out;
	const auto now = std::chrono::zoned_time{ std::chrono::current_zone(), std::chrono::system_clock::now() };
	out << std::format("Rings ++ {} carried Rings Logger over on {:%Y-%m-%d %H:%M:%S}.\n", plugin_version,
		std::chrono::floor<std::chrono::seconds>(now.get_local_time()));
	out << "Delete this file to carry the data folder and settings over again (files already here are kept).\n";
	for (const std::string& line : carryOverLog)
		out << line << "\n";
	try { rings::csv::Publish(folder / kCarryOverFile, out.str(), false); }
	catch (const std::exception& e)
	{
		LOG("Rings ++: carry-over still pending. {}", e.what());
		return;
	}

	if (carryOverLog.empty())
		return;
	LOG("Rings ++: Rings Logger is now Rings ++. Carried over from it:");
	LOG("Rings ++: {} settings migrated. Details are in the local migration report.", carryOverLog.size());
	gameWrapper->Toast("Rings ++", "Rings Logger is now Rings ++. Its data and settings were carried over, see the F6 console.",
		"default", 8.f);
	carryOverLog.clear();
}

// BakkesMod applies config.cfg only when the game starts. A plugin loaded later
// (plugin reload, or a new build swapped in while playing) would otherwise run on
// default settings, for example logging to the default CSV folder. So every load
// applies the saved ringspp_ values itself. At game start they are already set.
void ringspp::ApplySavedSettings()
{
	const auto saved = rings::ReadSavedCvars(gameWrapper->GetBakkesModPath() / "cfg" / "config.cfg", kCvarPrefix);
	int applied = 0;
	for (const auto& [name, value] : saved)
	{
		CVarWrapper cvar = cvarManager->getCvar(name);
		if (cvar.IsNull() || cvar.getStringValue() == value)
			continue;
		cvar.setValue(value);
		applied++;
	}
	if (applied > 0)
		LOG("Rings ++: applied {} saved settings from config.cfg (the plugin was loaded after the game started).", applied);
}

// Every load: plugins.cfg should load ringspp, not ringslogger, and a Rings Logger
// still running is unloaded so the two never log the same runs together.
void ringspp::StopOldPlugin()
{
	std::string message;
	const bool replaced = rings::ReplacePluginInPluginsCfg(gameWrapper->GetBakkesModPath() / "cfg" / "plugins.cfg", kOldPluginName, "ringspp", message);
	if (carryingOver && !replaced && !message.empty()) carryOverFailed = true;
	if (!message.empty())
		LOG("Rings ++: {}.", message);

	if (cvarManager->getCvar(std::string(kOldCvarPrefix) + "logging").IsNull())
	{
		StartCsvLogging();
		return;
	}
	gameWrapper->Toast("Rings ++", "Waiting for Rings Logger to unload. CSV rows will queue.", "default", 4.f);
	// Until the old logger has left, no journal replay or new CSV writes.
	gameWrapper->SetTimeout([this, alive = alive](GameWrapper*)
		{
			if (!*alive) return;
			const auto old = std::string(kOldCvarPrefix) + "logging";
			if (!cvarManager->getCvar(old).IsNull())
				cvarManager->executeCommand(std::string("plugin unload ") + kOldPluginName, false);
			if (cvarManager->getCvar(old).IsNull()) StartCsvLogging();
			else
			{
				LOG("Rings ++: waiting for Rings Logger to unload before writing CSVs.");
				waitingForOldLogger = true;
			}
		}, 0.5f);
}

void ringspp::StartCsvLogging()
{
	if (carryOverFailed)
	{
		for (const auto& line : carryOverLog) LOG("Rings ++: {}", line);
		gameWrapper->Toast("Rings ++", "Migration incomplete. CSV rows will queue until recovery. See F6.", "default", 10.f);
		LOG("Rings ++: migration incomplete. CSV logging paused until the next successful load.");
		return;
	}
	const bool firstAttempt = !csvStartupAttempted;
	csvStartupAttempted = true;
	const auto folder = rings::library::Utf8Path(cvarManager->getCvar("ringspp_csv_folder").getStringValue());
	csvReady = runTracker->InitializeCsv(folder);
	if (!csvReady)
	{
		retryCsvAt = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		if (firstAttempt)
			gameWrapper->Toast("Rings ++", "CSV startup failed. Queuing rows and retrying. See F6.", "default", 10.f);
		return;
	}
	FinishCarryOver();
}

void ringspp::LoadProfiles()
{
	std::string message;
	runTracker->TrustProfiles(false);
	bool trusted = false;
	auto profiles = rings::LoadMapProfiles(ProfilesPath(), message, &trusted);
	LOG("Rings ++: {}.", message);
	{
		std::lock_guard lock(settingsMutex);
		if (!trusted && !loadedProfiles.empty())
		{
			LOG("Rings ++: keeping the last valid profiles.");
			return;
		}
		if (!trusted) LOG("Rings ++: no previous profiles available. Using built-in settings.");
		loadedProfiles = profiles;
		thresholdRowsLoaded = false; // the settings page shows the file as now loaded
	}
	runTracker->SetProfiles(std::move(profiles));
	runTracker->TrustProfiles(trusted, ProfilesPath());
}

std::filesystem::path ringspp::ProfilesPath()
{
	return gameWrapper->GetDataFolder() / kDataFolderName / "map_profiles.json";
}

std::string ringspp::MapLabel()
{
	std::string engineMap = gameWrapper->GetCurrentMap();
	std::string lower = engineMap;
	for (char& c : lower)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	if (!engineMap.empty() && lower != "labs_underpass_p")
		return engineMap;
	const std::string fromStateFile = stateFilePath->empty() ? std::string() : ReadStateFileMapName();
	return fromStateFile.empty() ? engineMap : fromStateFile;
}

void ringspp::HookMapEvent(const std::string& eventName, bool dropsWorld)
{
	gameWrapper->HookEvent(eventName, [this, gate = callbacks, live = alive, eventName, dropsWorld](std::string)
		{
			std::lock_guard guard(*gate);
			if (!*live) return;
			if (ghost && dropsWorld)
				ghost->LeaveMap();
			if (runTracker && dropsWorld)
				runTracker->OnMapUnload();
			if (runTracker && eventName == "Function TAGame.LoadingScreen_TA.HandlePostLoadMap")
				runTracker->OnMapLoaded();
		});
}

std::string ringspp::ReadStateFileMapName()
{
	std::ifstream in{ rings::library::Utf8Path(*stateFilePath) };
	if (!in.is_open())
		return {};
	std::stringstream buffer;
	buffer << in.rdbuf();
	std::string text = buffer.str();

	// Trim, and drop a UTF-8 byte order mark if PowerShell wrote one.
	if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF && static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
		text.erase(0, 3);
	const auto first = text.find_first_not_of(" \t\r\n");
	if (first == std::string::npos)
		return {};
	const auto last = text.find_last_not_of(" \t\r\n");
	return text.substr(first, last - first + 1);
}
