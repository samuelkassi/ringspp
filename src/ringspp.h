#pragma once

#include "bakkesmod/plugin/bakkesmodplugin.h"
#include "bakkesmod/plugin/PluginSettingsWindow.h"
#include "overlay/Overlay.h"
#include "run/RunTracker.h"
#include "ghost/GhostPlayback.h"
#include "version.h"

struct ImFont;

#include <array>
#include <chrono>
#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

constexpr auto plugin_version = stringify(VERSION_MAJOR) "." stringify(VERSION_MINOR) "." stringify(VERSION_PATCH);
// Shown to players (plugin list, console, settings). Run files keep plugin_version.
#define RINGSPP_DISPLAY_VERSION stringify(VERSION_MAJOR) "." stringify(VERSION_MINOR) "." stringify(VERSION_PATCH) " beta"
constexpr auto plugin_display_version = RINGSPP_DISPLAY_VERSION;
constexpr auto kFeedbackUrl = "github.com/samuelkassi/ringspp/issues";

// Logs runs on the maps in map_profiles.json.
class ringspp : public BakkesMod::Plugin::BakkesModPlugin, public BakkesMod::Plugin::PluginSettingsWindow
{
public:
	void onLoad() override;
	void onUnload() override;

	// F2 settings page (SettingsWindow.cpp). Runs on the render thread: changes are
	// handed to the game thread with gameWrapper->Execute.
	void RenderSettings() override;
	std::string GetPluginName() override;
	void SetImGuiContext(uintptr_t ctx) override;

private:
	// One map's thresholds as the settings page edits them.
	struct ThresholdRow
	{
		std::string map;
		bool limitDeaths = false;
		int maxDeaths = 0;
		bool limitTime = false;
		char maxTime[16] = "";  // m:ss or seconds
		bool limitLevel = false;
		int minLevel = 0;
		std::string status;     // last save result
	};

	void SettingsCheckbox(const char* label, const std::string& cvarName);
	void SettingsSlider(const char* label, const std::string& cvarName, float min, float max, const char* format);
	void SettingsPath(const char* label, const std::string& cvarName, char* buffer, size_t size, bool folderPicker);
	void RenderGhostSettings();
	void RenderOverlaySettings();
	void RenderFileSettings();
	void RenderMapSettings();
	void RenderThresholds();
	void SaveThresholdRow(const ThresholdRow& row);
	std::filesystem::path ProfilesPath();

	// The dialog worker holds its own DLL reference and shares only the result
	// state and unload flag with the plugin.
	struct PickerTask;
	struct DialogPick
	{
		std::mutex mutex;
		bool open = false;
		std::atomic_bool ready = false;
		std::string path, error;
	};

	std::mutex settingsMutex;            // guards thresholdRows and loadedProfiles
	std::vector<ThresholdRow> thresholdRows;
	bool thresholdRowsLoaded = false;    // set false to reload from the profiles
	std::vector<rings::MapProfile> loadedProfiles;
	std::shared_ptr<DialogPick> folderPick = std::make_shared<DialogPick>();
	std::shared_ptr<DialogPick> ghostPick = std::make_shared<DialogPick>();
	std::shared_ptr<std::recursive_mutex> callbacks = std::make_shared<std::recursive_mutex>();
	std::shared_ptr<std::atomic_bool> alive = std::make_shared<std::atomic_bool>(true);
	std::string inputWarning;
	char csvFolderBuffer[32768 * 3] = "";
	char stateFileBuffer[32768 * 3] = "";
	char playerNameBuffer[64] = "";
	// Render-thread snapshot, independent of selection and catalogue changes.
	struct GhostDialog
	{
		rings::RunRecorder::GhostTarget target;
		std::filesystem::path file;
		std::string label;
		char name[41]{};
		using Action = rings::RunRecorder::ShareAction;
		Action action = Action::Rename;
		const char* Title() const
		{
			return action == Action::Export ? "Export ghost" : action == Action::Remove ? "Delete ghost" : "Rename ghost";
		}
	} ghostDialog;
	void DrawGhostDialog(bool canSubmit);
	bool buffersLoaded = false;

	// Player names in the run picker can use Greek or Cyrillic letters, which the
	// BakkesMod font lacks. On load a Windows font is copied to data\fonts (never
	// shipped with the plugin), then loaded as an ImGui font for the picker.
	void PrepareNameFont();          // game thread, on load
	bool CopyWindowsFont(const wchar_t* file, const std::string& target);
	ImFont* NameFont() { return nameFontFile ? LoadNameFont("ringspp_names", "ringspp_names.ttf", 0, nameFontRequested) : nullptr; }
	ImFont* LoadNameFont(const char* name, const std::string& file, int size, bool& requested);
	std::atomic<bool> nameFontFile = false;
	bool nameFontRequested = false;

	void HookMapEvent(const std::string& eventName, bool dropsWorld);
	std::string ReadStateFileMapName();
	std::string MapLabel();
	void LoadProfiles();

	// Rename from Rings Logger (0.6.0), on the first load only: copy the old data
	// folder and carry the old rings_ settings over to ringspp_. Every load: make
	// sure the old plugin is not loaded alongside.
	void StartCarryOver();
	void CarryOverSetting(const std::string& name);  // after ringspp_<name> is registered
	void FinishCarryOver();
	void StopOldPlugin();
	void ApplySavedSettings(); // every load: saved ringspp_ values from config.cfg
	void StartCsvLogging();
	bool csvReady = false;
	bool csvStartupAttempted = false;
	std::chrono::steady_clock::time_point retryCsvAt{};
	bool waitingForOldLogger = false;
	bool carryOverFailed = false;
	bool carryingOver = false;
	std::map<std::string, std::string> oldSettings;  // by name without the prefix
	std::vector<std::string> carryOverLog;

	std::unique_ptr<rings::RunRecorder> recorder; // declared before runTracker, which points at it
	std::unique_ptr<rings::RunTracker> runTracker;
	std::unique_ptr<rings::GhostPlayback> ghost;
	rings::Overlay overlay;
	// Empty by default: only players who swap maps over Underpass with a script that
	// writes the map's name to a file need it.
	std::shared_ptr<std::string> stateFilePath = std::make_shared<std::string>();
};
