#include "pch.h"
#include "FileText.h"
#include "ringspp.h"

#include "imgui.h"
#include "bakkesmod/wrappers/GuiManagerWrapper.h"
#include "run/MapProfiles.h"
#include "run/CsvStore.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl.h>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")

// RenderSettings runs on the render thread, so cvar and file changes are handed to
// the game thread with gameWrapper->Execute instead of being made here.

namespace
{
	// The CSV folder and ghost file pickers share the same unload-safe dialog thread.
	std::string PickDialog(const std::string& startFolder, const std::atomic_bool& alive, bool ghostFile)
	{
		std::string result;
		if (!alive)
			return result;
		const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
		if (FAILED(init)) throw std::runtime_error("Cannot initialize the Windows picker");
		IFileOpenDialog* dialog = nullptr;
		if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
		{
			DWORD options = 0;
			dialog->GetOptions(&options);
			dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST |
				(ghostFile ? FOS_FILEMUSTEXIST : FOS_PICKFOLDERS));
			if (ghostFile)
			{
				const COMDLG_FILTERSPEC filter{ L"Rings ++ ghost (*.rlghost)", L"*.rlghost" };
				dialog->SetFileTypes(1, &filter);
				dialog->SetTitle(L"Rings ++: import a ghost");
			}
			else
				dialog->SetTitle(L"Rings ++: choose the folder for the CSV files");
			if (!startFolder.empty())
			{
				const auto wide = rings::library::Utf8Path(startFolder).wstring();
				IShellItem* start = nullptr;
				if (!wide.empty() && SUCCEEDED(SHCreateItemFromParsingName(wide.c_str(), nullptr, IID_PPV_ARGS(&start))))
				{
					dialog->SetFolder(start);
					start->Release();
				}
			}
			// Close on the dialog's own apartment. Show pumps messages, so no
			// game-thread wait or cross-thread COM call is needed on unload.
			static thread_local IFileOpenDialog* current = nullptr;
			static thread_local const std::atomic_bool* running = nullptr;
			current = dialog;
			running = &alive;
			const UINT_PTR timer = SetTimer(nullptr, 0, 200, [](HWND, UINT, UINT_PTR, DWORD) {
				if (current && running && !*running)
					current->Close(HRESULT_FROM_WIN32(ERROR_CANCELLED));
			});
			const HRESULT shown = alive ? dialog->Show(nullptr) : E_ABORT;
			if (timer)
				KillTimer(nullptr, timer);
			current = nullptr;
			running = nullptr;
			IShellItem* item = nullptr;
			if (alive && SUCCEEDED(shown) && SUCCEEDED(dialog->GetResult(&item)))
			{
				PWSTR path = nullptr;
				if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
				{
					result = rings::library::PathText(path);
					CoTaskMemFree(path);
				}
				item->Release();
			}
			dialog->Release();
			if (alive && result.empty() && shown != HRESULT_FROM_WIN32(ERROR_CANCELLED))
			{
				CoUninitialize();
				throw std::runtime_error("Cannot read the selected Windows path");
			}
		}
		else
		{
			CoUninitialize();
			throw std::runtime_error("Cannot create file picker");
		}
		CoUninitialize();
		return result;
	}

	std::string FormatLimitTime(double seconds)
	{
		const long long ms = std::llround(seconds * 1000.0);
		if (ms % 1000 == 0)
			return std::format("{}:{:02}", ms / 60000, (ms / 1000) % 60);
		return std::format("{}:{:02}.{:03}", ms / 60000, (ms / 1000) % 60, ms % 1000);
	}

	// "m:ss", "m:ss.mmm" or seconds. Nothing when unreadable.
	std::optional<double> ParseLimitTime(const char* text)
	{
		return rings::csv::Clock(text);
	}
}

// The shared result alone cannot keep worker code mapped across a hot reload.
// Take a temporary module reference before starting the thread, then release it
// and exit atomically after all C++ objects (including the task) are gone.
struct ringspp::PickerTask
{
	std::shared_ptr<DialogPick> pick;
	std::shared_ptr<std::atomic_bool> alive;
	std::string start;
	bool ghostFile;
	HMODULE module = nullptr;

	static DWORD WINAPI Run(void* context)
	{
		HMODULE module;
		{
			std::unique_ptr<PickerTask> task(static_cast<PickerTask*>(context));
			module = task->module;
			std::string chosen, error;
			try { chosen = PickDialog(task->start, *task->alive, task->ghostFile); }
			catch (...) { error = "Could not read the selected path. The previous setting was kept."; }
			std::lock_guard lock(task->pick->mutex);
			task->pick->open = false;
			task->pick->error = std::move(error);
			if (*task->alive && !chosen.empty())
			{
				task->pick->path = std::move(chosen);
				task->pick->ready = true;
			}
		}
		FreeLibraryAndExitThread(module, 0);
	}

	static void Start(std::shared_ptr<DialogPick> pick, std::shared_ptr<std::atomic_bool> alive, std::string start, bool ghostFile = false)
	{
		auto task = std::make_unique<PickerTask>(PickerTask{ pick, alive, std::move(start), ghostFile });
		std::lock_guard lock(pick->mutex);
		if (pick->open || pick->ready || !*alive || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
			reinterpret_cast<LPCWSTR>(&Run), &task->module))
			return;
		pick->error.clear();
		pick->open = true;
		auto* context = task.release();
		if (HANDLE thread = CreateThread(nullptr, 0, Run, context, 0, nullptr))
			CloseHandle(thread);
		else
		{
			task.reset(context);
			pick->open = false;
			pick->error = "Could not start the Windows picker.";
			FreeLibrary(task->module);
		}
	}
};

std::string ringspp::GetPluginName()
{
	return "Rings ++";
}

void ringspp::SetImGuiContext(uintptr_t ctx)
{
	ImGui::SetCurrentContext(reinterpret_cast<ImGuiContext*>(ctx));
}

// Copies a font from the Windows font folder to data\fonts, where BakkesMod loads
// fonts from (the plugin never ships one). Kept if it is already there.
bool ringspp::CopyWindowsFont(const wchar_t* file, const std::string& target)
{
	namespace fs = std::filesystem;
	std::error_code error;
	const fs::path folder = gameWrapper->GetDataFolder() / "fonts";
	const fs::path to = folder / target;
	if (fs::is_regular_file(to, error) && fs::file_size(to, error) > 0)
		return true;
	wchar_t windows[MAX_PATH]{};
	const UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
	if (length == 0 || length >= MAX_PATH)
		return false;
	const fs::path source = fs::path(windows) / L"Fonts" / file;
	if (!fs::is_regular_file(source, error))
		return false;
	fs::create_directories(folder, error);
	const fs::path temp = folder / (target + ".tmp");
	if (fs::copy_file(source, temp, fs::copy_options::overwrite_existing, error))
	{
		fs::rename(temp, to, error);
		if (!error)
		{
			LOG("Rings ++: copied {} to {}.", rings::text::Path(source), rings::text::Path(to));
			return true;
		}
	}
	fs::remove(temp, error);
	return false;
}

void ringspp::PrepareNameFont()
{
	for (const wchar_t* name : { L"segoeui.ttf", L"arial.ttf", L"tahoma.ttf" })
		if (CopyWindowsFont(name, "ringspp_names.ttf"))
		{
			nameFontFile = true;
			break;
		}
	if (!nameFontFile)
		LOG("Rings ++: no Windows font found for player names; the run picker shows some letters as ?.");

}

// Basic Latin and Latin-1, Latin Extended A and B, Greek, Cyrillic, general punctuation.
// size 0 matches the BakkesMod font. Loading is queued, so the first frames get null.
ImFont* ringspp::LoadNameFont(const char* name, const std::string& file, int size, bool& requested)
{
	// ImGui keeps this pointer for as long as the font exists and reads it again each
	// time the font atlas is rebuilt, which can be after this plugin is unloaded (hot
	// reload). Memory inside the DLL is gone then: the 16 Dec 23:45 crash. So the list
	// lives on the process heap and is never freed (a few bytes per plugin load).
	static const ImWchar* ranges = []
	{
		static constexpr ImWchar list[] = { 0x0020, 0x024F, 0x0370, 0x03FF, 0x0400, 0x052F, 0x2000, 0x206F, 0 };
		void* memory = HeapAlloc(GetProcessHeap(), 0, sizeof(list));
		if (memory)
			std::memcpy(memory, list, sizeof(list));
		return static_cast<const ImWchar*>(memory);
	}();
	if (!ranges)
		return nullptr;
	auto gui = gameWrapper->GetGUIManager();
	if (!requested)
	{
		requested = true;
		if (size <= 0)
			size = std::max(10, static_cast<int>(std::lround(ImGui::GetFontSize())));
		gui.LoadFont(name, file, size, nullptr, ranges);
	}
	return gui.GetFont(name);
}

void ringspp::SettingsCheckbox(const char* label, const std::string& cvarName)
{
	CVarWrapper cvar = cvarManager->getCvar(cvarName);
	if (cvar.IsNull())
		return;
	bool value = cvar.getBoolValue();
	if (ImGui::Checkbox(label, &value))
		gameWrapper->Execute([cvar, value](GameWrapper*) mutable { cvar.setValue(value ? 1 : 0); });
}

void ringspp::SettingsSlider(const char* label, const std::string& cvarName, float min, float max, const char* format)
{
	CVarWrapper cvar = cvarManager->getCvar(cvarName);
	if (cvar.IsNull())
		return;
	float value = cvar.getFloatValue();
	if (ImGui::SliderFloat(label, &value, min, max, format))
		gameWrapper->Execute([cvar, value](GameWrapper*) mutable { cvar.setValue(value); });
}

// A text box for a path, saved with Apply (not on every key press, since a
// changed CSV folder copies the files there). With a folder picker, Browse opens
// the Windows folder dialog.
void ringspp::SettingsPath(const char* label, const std::string& cvarName, char* buffer, size_t size, bool folderPicker)
{
	CVarWrapper cvar = cvarManager->getCvar(cvarName);
	if (cvar.IsNull())
		return;
	ImGui::PushID(label);
	ImGui::TextUnformatted(label);
	const auto& style = ImGui::GetStyle();
	const float margin = 2.f * style.FramePadding.x + style.ItemSpacing.x;
	float buttons = ImGui::CalcTextSize("Apply").x + margin;
	if (folderPicker) buttons += ImGui::CalcTextSize("Browse...").x + margin;
	ImGui::PushItemWidth(std::max(80.f, ImGui::GetContentRegionAvail().x - buttons));
	ImGui::InputText("##path", buffer, size);
	ImGui::PopItemWidth();
	ImGui::SameLine();
	if (ImGui::Button("Apply"))
	{
		const std::string value = buffer;
		gameWrapper->Execute([cvar, value](GameWrapper*) mutable { cvar.setValue(value); });
	}
	if (folderPicker)
	{
		ImGui::SameLine();
		bool open;
		{
			std::lock_guard lock(folderPick->mutex);
			open = folderPick->open;
			if (!folderPick->error.empty()) ImGui::TextWrapped("%s", folderPick->error.c_str());
		}
		if (open)
			ImGui::TextUnformatted("(choose a folder in the dialog)");
		else if (ImGui::Button("Browse..."))
			PickerTask::Start(folderPick, alive, buffer);

		// A folder chosen in the dialog is applied straight away.
		std::string chosen;
		{
			std::lock_guard lock(folderPick->mutex);
			if (*alive && folderPick->ready)
			{
				chosen = folderPick->path;
				folderPick->ready = false;
			}
		}
		if (!chosen.empty())
		{
			if (chosen.size() >= size || !rings::text::Valid(chosen))
			{
				inputWarning = "The chosen path could not be stored. The previous folder was kept.";
				ImGui::PopID();
				return;
			}
			strcpy_s(buffer, size, chosen.c_str());
			gameWrapper->Execute([cvar, chosen, alive = alive](GameWrapper*) mutable { if (*alive) cvar.setValue(chosen); });
		}
	}
	ImGui::PopID();
}

void ringspp::DrawGhostDialog(bool canSubmit)
{
	const auto& dialog = ghostDialog;
	using Action = GhostDialog::Action;
	const char* title = dialog.Title();
	if (!ImGui::IsPopupOpen(title)) return;
	ImGui::SetNextWindowSize(ImVec2(440, 0), ImGuiCond_Always);
	if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
	ImFont* font = NameFont();
	if (font) ImGui::PushFont(font);
	ImGui::TextWrapped("%s  |  %s  |  %s", dialog.target.map.c_str(),
		dialog.target.key.player.c_str(), dialog.target.key.runId.c_str());
	ImGui::Separator();
	if (dialog.action == Action::Export)
	{
		ImGui::TextWrapped("Export saves a local copy of the original recording. It can include the recorded player name, preset name, item instance IDs, map, date, time, inputs and movement.");
		ImGui::TextWrapped("A local rename only changes the display label. Anyone you share the file with can read the original details.");
	}
	else if (dialog.action == Action::Remove)
		ImGui::TextWrapped("%s", rings::library::DeleteQuestion(dialog.label).c_str());
	else
	{
		ImGui::TextWrapped("%s", dialog.label.c_str());
		if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
		ImGui::InputText("Display name", ghostDialog.name, sizeof(ghostDialog.name), ImGuiInputTextFlags_AutoSelectAll);
		ImGui::TextWrapped("Leave blank to restore the original name. The recording and its export keep the original player name.");
	}
	if (font) ImGui::PopFont();
	if (!canSubmit) ImGui::TextWrapped("The map changed or the library is busy. Cancel and try again.");
	if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
	if (canSubmit)
	{
		ImGui::SameLine();
		if (ImGui::Button(dialog.action == Action::Export ? "Export copy" : dialog.action == Action::Remove ? "Move to Recycle Bin" : "Save name"))
		{
			gameWrapper->Execute([this, alive = alive, request = dialog](GameWrapper*) {
				if (!*alive || !recorder) return;
				if (request.action == Action::Export)
				{
					if (ghost) ghost->Export(request.target.map, request.target.key, request.target.stamp);
				}
				else recorder->Share(request.action, request.file, request.target, request.name);
			});
			ImGui::CloseCurrentPopup();
		}
	}
	ImGui::EndPopup();
}

void ringspp::RenderSettings()
{
	if (!buffersLoaded)
	{
		auto load = [&](auto& buffer, const char* name, bool path) {
			const auto value = cvarManager->getCvar(name).getStringValue();
			const auto shown = rings::text::Prefix(value, sizeof(buffer) - 1);
			if (shown != value)
				inputWarning = std::format("{} is too long or invalid UTF-8. Check it before applying.", name);
			strcpy_s(buffer, path && shown != value ? "" : shown.c_str());
		};
		load(csvFolderBuffer, "ringspp_csv_folder", true);
		load(stateFileBuffer, "ringspp_state_file", true);
		load(playerNameBuffer, "ringspp_player_name", false);
		buffersLoaded = true;
	}

	if (!inputWarning.empty()) ImGui::TextWrapped("%s", inputWarning.c_str());
	ImGui::TextWrapped("Rings ++ %s    |    Feedback at %s", plugin_display_version, kFeedbackUrl);
	ImGui::Spacing();
	SettingsCheckbox("Log runs", "ringspp_logging");
	ImGui::SameLine();
	SettingsCheckbox("Show overlay", "ringspp_overlay");
	if (ghost)
	{
		ImGui::SameLine();
		SettingsCheckbox("Race a ghost", "ringspp_ghost_enabled");
	}
	ImGui::Spacing();

	if (!ImGui::BeginTabBar("##ringspp_settings")) return;
	if (ghost && ImGui::BeginTabItem("Ghost"))
	{
		RenderGhostSettings();
		ImGui::EndTabItem();
	}
	if (ImGui::BeginTabItem("Overlay"))
	{
		RenderOverlaySettings();
		ImGui::EndTabItem();
	}
	if (ImGui::BeginTabItem("Files"))
	{
		RenderFileSettings();
		ImGui::EndTabItem();
	}
	if (ImGui::BeginTabItem("Maps"))
	{
		RenderMapSettings();
		ImGui::EndTabItem();
	}
	ImGui::EndTabBar();
}

void ringspp::RenderGhostSettings()
{
	const auto menu = ghost->Snapshot();
	const auto sharing = recorder->Sharing();
	bool choosing;
	{
		std::lock_guard lock(ghostPick->mutex);
		choosing = ghostPick->open || ghostPick->ready;
		if (!ghostPick->error.empty()) ImGui::TextWrapped("%s", ghostPick->error.c_str());
	}
	const bool canShare = !choosing && !sharing.busy;
	bool openDialog = false;
	if (menu.map.empty() || !menu.choices)
		ImGui::TextWrapped("Load a supported rings map in Free Play with logging enabled to choose a run.");
	else
	{
		// The status and run labels hold player names.
		ImFont* names = NameFont();
		if (names) ImGui::PushFont(names);
		ImGui::Text("%s  |  %s", menu.map.c_str(), menu.status.c_str());
		const char* preview = nullptr;
		for (const auto& c : *menu.choices)
		{
			if (c.id == menu.selected)
				preview = c.label.c_str();
			else if (preview)
				break; // Choices are sorted by run ID, with PB first.
		}
		// The built-in preview and Selectable both interpret ##. Draw the
		// original UTF-8 text separately, using only stable IDs for widgets.
		const auto origin = ImGui::GetCursorScreenPos();
		const auto padding = ImGui::GetStyle().FramePadding;
		const float width = ImGui::CalcItemWidth();
		const float height = ImGui::GetFrameHeight();
		if (ImGui::BeginCombo("Run", nullptr))
		{
			for (const auto& c : *menu.choices)
			{
				const bool picked = c.id == menu.selected;
				ImGui::PushID(c.rowId.c_str());
				const auto& key = c.id.empty() ? menu.best : c.id;
				if (canShare && !key.empty())
				{
					const bool exporting = ImGui::SmallButton("Export");
					ImGui::SameLine();
					const bool rename = ImGui::SmallButton("Rename");
					ImGui::SameLine();
					const bool remove = ImGui::SmallButton("Delete");
					if (exporting || rename || remove)
					{
						ghostDialog.target = { menu.map, key, c.stamp };
						ghostDialog.file = c.file;
						ghostDialog.label = c.label;
						ghostDialog.action = exporting ? GhostDialog::Action::Export :
							remove ? GhostDialog::Action::Remove : GhostDialog::Action::Rename;
						ghostDialog.name[0] = 0;
						if (rename) strcpy_s(ghostDialog.name, c.customName.c_str());
						openDialog = true;
						ImGui::CloseCurrentPopup();
					}
					ImGui::SameLine();
				}
				const auto pos = ImGui::GetCursorScreenPos();
				const auto size = ImGui::CalcTextSize(c.label.c_str(), nullptr, false);
				if (ImGui::Selectable("##run", picked, 0, size))
					gameWrapper->Execute([this, alive = alive, map = menu.map, id = c.id, stamp = c.stamp](GameWrapper*) {
						if (*alive && ghost) ghost->Select(map, id, stamp);
					});
				ImGui::GetWindowDrawList()->AddText(pos, ImGui::GetColorU32(ImGuiCol_Text), c.label.c_str());
				if (picked) ImGui::SetItemDefaultFocus();
				ImGui::PopID();
			}
			ImGui::EndCombo();
		}
		// Back on the parent window and its own texture stack.
		auto* draw = ImGui::GetWindowDrawList();
		if (width > height)
		{
			draw->PushClipRect(origin, ImVec2(origin.x + width - height, origin.y + height), true);
			draw->AddText(ImVec2(origin.x + padding.x, origin.y + padding.y), ImGui::GetColorU32(ImGuiCol_Text),
				preview ? preview : "Unavailable");
			draw->PopClipRect();
		}
		if (names) ImGui::PopFont();
	}
	// Open at the settings window level, after the combo and row ID have closed.
	if (openDialog)
		ImGui::OpenPopup(ghostDialog.Title());
	DrawGhostDialog(canShare && ghostDialog.target.map == menu.map);
	if (canShare)
	{
		if (ImGui::Button("Import ghost..."))
			PickerTask::Start(ghostPick, alive, {}, true);
		ImGui::SameLine();
		if (ImGui::Button("Refresh runs"))
			gameWrapper->Execute([this, alive = alive](GameWrapper*) {
				if (*alive && recorder) recorder->Share(rings::RunRecorder::ShareAction::Inbox);
			});
	}
	if (choosing)
		ImGui::TextUnformatted("Choose a .rlghost file in the dialog.");
	else if (!sharing.message.empty())
	{
		ImFont* names = NameFont();
		if (names) ImGui::PushFont(names);
		ImGui::TextWrapped("%s", sharing.message.c_str());
		if (names) ImGui::PopFont();
	}
	if (ImGui::TreeNode("Sharing and switching runs"))
	{
		ImGui::TextWrapped("Open Run to export, rename or delete a recording. Reload the map to switch ghosts.");
		ImGui::TextWrapped("Refresh runs checks data\\ringspp\\inbox for .rlghost files. Imported ghosts are for racing only. A matching fingerprint cannot confirm the map version.");
		ImGui::TreePop();
	}

	ImGui::Spacing();
	ImGui::Separator();
	SettingsCheckbox("Show ghost boost", "ringspp_ghost_boost");
	auto trail = cvarManager->getCvar("ringspp_ghost_trail");
	int choice = trail.getIntValue() - 1;
	if (ImGui::Combo("Boost style", &choice, rings::GhostPlayback::boosts, 16))
		gameWrapper->Execute([trail, choice](GameWrapper*) mutable { trail.setValue(choice + 1); });
	ImGui::TextDisabled("Reload the map to apply a new style.");
	ImGui::Spacing();
	if (ImGui::CollapsingHeader("Appearance"))
	{
		auto rgb = cvarManager->getCvar("ringspp_ghost_rgb");
		const int colour = rgb.getIntValue();
		float channels[] = { ((colour >> 16) & 255) / 255.f, ((colour >> 8) & 255) / 255.f, (colour & 255) / 255.f };
		if (ImGui::ColorEdit3("Ghost colour", channels))
		{
			int value = 0;
			for (const auto channel : channels)
				value = value * 256 + static_cast<int>(std::lround(std::clamp(channel, 0.f, 1.f) * 255));
			gameWrapper->Execute([rgb, value](GameWrapper*) mutable { rgb.setValue(value); });
		}
		SettingsSlider("Ghost opacity", "ringspp_ghost_opacity", 0.f, 100.f, "%.0f%%");
		SettingsSlider("Fade distance (0 = off)", "ringspp_ghost_fade", 0.f, 5000.f, "%.0f uu");
		SettingsCheckbox("Show name, time and live gap", "ringspp_ghost_tag");
		SettingsCheckbox("Use Latin letters on the name tag", "ringspp_ghost_romanize");
		ImGui::TextWrapped("Green means ahead, red means behind. The gap disappears when you stray from the recorded path.");
	}
	if (ImGui::CollapsingHeader("Driving aids"))
	{
		SettingsCheckbox("Mark ghost deaths", "ringspp_ghost_deaths");
		SettingsCheckbox("Show upcoming ghost path (1.5 seconds)", "ringspp_ghost_path");
		SettingsCheckbox("Show ghost inputs", "ringspp_ghost_inputs");
	}
}

void ringspp::RenderOverlaySettings()
{
	SettingsCheckbox("Show level split", "ringspp_overlay_level_split");
	SettingsCheckbox("Show cumulative split", "ringspp_overlay_total_split");
	CVarWrapper compare = cvarManager->getCvar("ringspp_split_compare");
	if (!compare.IsNull())
	{
		int mode = std::clamp(compare.getIntValue(), 0, 2);
		const char* modes[] = { "PB run", "Gold splits (level split only)", "The ghost being raced" };
		if (ImGui::Combo("Splits compare against", &mode, modes, 3))
			gameWrapper->Execute([compare, mode](GameWrapper*) mutable { compare.setValue(mode); });
		if (mode == 1)
			ImGui::TextWrapped("Gold splits use your best time per level. Cumulative splits use your PB run.");
		else if (mode == 2)
			ImGui::TextWrapped("Splits use your PB when the ghost is imported or no ghost is loaded.");
	}

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::TextUnformatted("Position and size");
	SettingsSlider("Horizontal position", "ringspp_overlay_x", 0.f, 1.f, "%.3f");
	SettingsSlider("Vertical position", "ringspp_overlay_y", 0.f, 1.f, "%.3f");
	SettingsSlider("Size", "ringspp_overlay_size", 0.25f, 3.f, "%.2f");
}

void ringspp::RenderFileSettings()
{
	ImGui::TextUnformatted("CSV files");
	SettingsPath("CSV folder", "ringspp_csv_folder", csvFolderBuffer, sizeof(csvFolderBuffer), true);
	ImGui::TextWrapped("Switching to an empty folder copies your history. The original files stay in place.");
	if (ImGui::Button("Rebuild runs.csv now"))
		gameWrapper->Execute([this, alive = alive](GameWrapper*)
			{
				if (*alive)
					LOG("Rings ++: {}", runTracker->RebuildRuns() ? "runs.csv rebuilt."
						: "runs.csv could not be written now, it is rebuilt when it can be.");
			});
	ImGui::Spacing();
	ImGui::Separator();
	ImGui::TextUnformatted("Run recording");
	SettingsCheckbox("Record every run to a ghost file", "ringspp_record");
	ImFont* names = NameFont();
	if (names) ImGui::PushFont(names);
	SettingsPath("Recording name (leave blank for your Rocket League name)", "ringspp_player_name",
		playerNameBuffer, sizeof(playerNameBuffer), false);
	if (names) ImGui::PopFont();
	CVarWrapper keep = cvarManager->getCvar("ringspp_ghost_keep");
	if (!keep.IsNull())
	{
		int mode = keep.getIntValue();
		const char* modes[] = { "All runs", "PB and gold split runs, plus the last N", "PB and gold split runs only" };
		if (ImGui::Combo("Run files to keep", &mode, modes, 3))
			gameWrapper->Execute([keep, mode](GameWrapper*) mutable { keep.setValue(mode); });
		if (mode == 1)
		{
			CVarWrapper last = cvarManager->getCvar("ringspp_ghost_keep_last");
			int n = last.IsNull() ? 20 : last.getIntValue();
			if (!last.IsNull() && ImGui::SliderInt("Recent runs", &n, 1, 200))
				gameWrapper->Execute([last, n](GameWrapper*) mutable { last.setValue(n); });
		}
	}
	ImGui::TextWrapped("Recordings stay in the BakkesMod data folder under ringspp\\maps.");

	if (ImGui::CollapsingHeader("Air roll"))
	{
		ImGui::TextWrapped("A run is labelled Constant left or Constant right when that air roll direction is held "
			"for at least this share of its time in the air.");
		SettingsSlider("Constant at or above (%)", "ringspp_airroll_constant_pct", 1.f, 100.f, "%.0f");
	}
}

void ringspp::RenderMapSettings()
{
	ImGui::TextWrapped("Speed Rings 3 counts paused time on resume. Neon Heights, Ice and Medieval stop the clock while paused.");
	if (ImGui::CollapsingHeader("Thresholds", ImGuiTreeNodeFlags_DefaultOpen))
		RenderThresholds();

	if (ImGui::CollapsingHeader("Map detection"))
	{
		ImGui::TextWrapped("Rings ++ checks the map fingerprint first. If you swap maps over Underpass, you can also provide the file where your script writes the map name.");
		SettingsPath("State file (optional)", "ringspp_state_file", stateFileBuffer, sizeof(stateFileBuffer), false);
	}
}

void ringspp::RenderThresholds()
{
	ImGui::TextWrapped("A run that breaks a limit is marked excluded in runs.csv and does not count as a PB. "
		"Nothing is deleted, and changing a limit checks all past runs again.");

	std::lock_guard lock(settingsMutex);
	if (!thresholdRowsLoaded)
	{
		thresholdRows.clear();
		for (const rings::MapProfile& p : loadedProfiles)
		{
			ThresholdRow row;
			row.map = p.name;
			row.limitDeaths = p.maxDeaths.has_value();
			row.maxDeaths = p.maxDeaths.value_or(0);
			row.limitTime = p.maxTimeS.has_value();
			snprintf(row.maxTime, sizeof(row.maxTime), "%s", p.maxTimeS ? FormatLimitTime(*p.maxTimeS).c_str() : "");
			row.limitLevel = p.minLevel.has_value();
			row.minLevel = p.minLevel.value_or(p.finalLevel);
			thresholdRows.push_back(row);
		}
		thresholdRowsLoaded = true;
	}

	for (ThresholdRow& row : thresholdRows)
	{
		ImGui::PushID(row.map.c_str());
		if (ImGui::TreeNode(row.map.c_str()))
		{
			ImGui::Checkbox("Max deaths", &row.limitDeaths);
			if (row.limitDeaths)
			{
				ImGui::SameLine();
				ImGui::PushItemWidth(120.f);
				ImGui::InputInt("##deaths", &row.maxDeaths);
				ImGui::PopItemWidth();
				row.maxDeaths = std::max(0, row.maxDeaths);
			}
			ImGui::Checkbox("Max time (m:ss)", &row.limitTime);
			if (row.limitTime)
			{
				ImGui::SameLine();
				ImGui::PushItemWidth(120.f);
				ImGui::InputText("##time", row.maxTime, sizeof(row.maxTime));
				ImGui::PopItemWidth();
			}
			ImGui::Checkbox("Min level reached", &row.limitLevel);
			if (row.limitLevel)
			{
				ImGui::SameLine();
				ImGui::PushItemWidth(120.f);
				ImGui::InputInt("##level", &row.minLevel);
				ImGui::PopItemWidth();
				row.minLevel = std::max(1, row.minLevel);
			}
			const bool timeOk = !row.limitTime || ParseLimitTime(row.maxTime).has_value();
			if (!timeOk)
				ImGui::TextUnformatted("Max time must be like 17:30 or a number of seconds.");
			else if (ImGui::Button("Save"))
			{
				row.status = "saving...";
				SaveThresholdRow(row);
			}
			if (!row.status.empty())
			{
				ImGui::SameLine();
				ImGui::TextUnformatted(row.status.c_str());
			}
			ImGui::TreePop();
		}
		ImGui::PopID();
	}
}

// Called with settingsMutex held. The file and the tracker are changed on the game thread.
void ringspp::SaveThresholdRow(const ThresholdRow& row)
{
	const std::string map = row.map;
	const std::optional<int> maxDeaths = row.limitDeaths ? std::optional<int>(row.maxDeaths) : std::nullopt;
	const std::optional<double> maxTime = row.limitTime ? ParseLimitTime(row.maxTime) : std::nullopt;
	const std::optional<int> minLevel = row.limitLevel ? std::optional<int>(row.minLevel) : std::nullopt;
	gameWrapper->Execute([this, alive = alive, map, maxDeaths, maxTime, minLevel](GameWrapper*)
		{
			if (!*alive)
				return;
			std::string message;
			bool ok = false;
			try
			{
				if (!runTracker || !runTracker->ProfilesCurrent())
					message = "Profiles changed or unavailable. Changes were not saved.";
				else
				{
					runTracker->TrustProfiles(false);
					ok = rings::SaveThresholds(ProfilesPath(), map, maxDeaths, maxTime, minLevel, message);
					if (ok)
					{
						runTracker->SetThresholds(map, maxDeaths, maxTime, minLevel);
						runTracker->TrustProfiles(true, ProfilesPath());
					}
				}
			}
			catch (const std::exception& e) { ok = false; message = e.what(); }
			if (!ok && runTracker)
			{
				runTracker->TrustProfiles(false);
				message += " Retention paused. Correct the file if needed, then restart Rocket League to resume retention and save changes.";
			}
			LOG("Rings ++: {}.", message);

			std::lock_guard lock(settingsMutex);
			for (rings::MapProfile& p : loadedProfiles)
				if (ok && p.name == map)
				{
					p.maxDeaths = maxDeaths;
					p.maxTimeS = maxTime;
					p.minLevel = minLevel;
				}
			for (ThresholdRow& r : thresholdRows)
				if (r.map == map)
					r.status = ok ? "Saved" : message;
		});
}
