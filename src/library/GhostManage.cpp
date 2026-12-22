#include "pch.h"
#include "library/GhostManage.h"
#include "library/GhostShare.h"
#include "record/GhostFile.h"

#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl.h>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

#include <algorithm>
#include <cmath>
#include <format>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;

namespace rings::library
{
	namespace
	{
		constexpr const char* kNamesFile = "names.json";

		// True if file is inside mapFolder/runs or mapFolder/imported (any depth).
		bool InGhostFolder(const fs::path& mapFolder, const fs::path& file)
		{
			std::error_code ec;
			const fs::path base = fs::weakly_canonical(mapFolder, ec);
			if (ec)
				return false;
			const fs::path target = fs::weakly_canonical(file, ec);
			if (ec)
				return false;
			const fs::path rel = target.lexically_relative(base);
			if (rel.empty() || rel.begin() == rel.end())
				return false;
			auto it = rel.begin();
			const fs::path first = *it;
			if (first != "runs" && first != "imported")
				return false;
			for (const fs::path& part : rel)
				if (part == "..")
					return false;
			return std::distance(rel.begin(), rel.end()) >= 2;
		}

		// Refuse a Shell fallback to permanent deletion, including a second
		// PreDeleteItem call without recycling when the bin is unavailable.
		class RecycleOnly final : public Microsoft::WRL::RuntimeClass<
			Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IFileOperationProgressSink>
		{
		public:
			std::string expectedStamp;
			IFACEMETHODIMP PreDeleteItem(DWORD flags, IShellItem* item) override
			{
				if (!(flags & TSF_DELETE_RECYCLE_IF_POSSIBLE) || !item) return E_ABORT;
				PWSTR path = nullptr;
				if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path) return E_ABORT;
				HRESULT result = E_ABORT;
				try { if (!expectedStamp.empty() && FileStamp(path) == expectedStamp) result = S_OK; }
				catch (...) {}
				CoTaskMemFree(path);
				return result;
			}
			IFACEMETHODIMP PostDeleteItem(DWORD, IShellItem*, HRESULT, IShellItem*) override { return S_OK; }
			IFACEMETHODIMP StartOperations() override { return S_OK; }
			IFACEMETHODIMP FinishOperations(HRESULT) override { return S_OK; }
			IFACEMETHODIMP PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
			IFACEMETHODIMP PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
			IFACEMETHODIMP PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
			IFACEMETHODIMP PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
			IFACEMETHODIMP PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
			IFACEMETHODIMP PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
			IFACEMETHODIMP PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
			IFACEMETHODIMP PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
			IFACEMETHODIMP UpdateProgress(UINT, UINT) override { return S_OK; }
			IFACEMETHODIMP ResetTimer() override { return S_OK; }
			IFACEMETHODIMP PauseTimer() override { return S_OK; }
			IFACEMETHODIMP ResumeTimer() override { return S_OK; }
		};

		bool SendToRecycleBin(const fs::path& file, const std::string& stamp)
		{
			if (!file.is_absolute() || GetDriveTypeW(file.root_path().c_str()) != DRIVE_FIXED)
				return false;
			if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)))
				return false;
			struct Apartment { ~Apartment() { CoUninitialize(); } } apartment;
			Microsoft::WRL::ComPtr<IFileOperation> op;
			Microsoft::WRL::ComPtr<IShellItem> item;
			auto guard = Microsoft::WRL::Make<RecycleOnly>();
			if (!guard) return false;
			guard->expectedStamp = stamp;
			BOOL aborted = TRUE;
			std::error_code ec;
			return SUCCEEDED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&op)))
				&& SUCCEEDED(op->SetOperationFlags(FOFX_RECYCLEONDELETE | FOFX_EARLYFAILURE | FOF_NO_UI))
				&& SUCCEEDED(SHCreateItemFromParsingName(file.c_str(), nullptr, IID_PPV_ARGS(&item)))
				&& SUCCEEDED(op->DeleteItem(item.Get(), guard.Get()))
				&& SUCCEEDED(op->PerformOperations())
				&& SUCCEEDED(op->GetAnyOperationsAborted(&aborted)) && !aborted
				&& !fs::exists(file, ec) && !ec;
		}
	}

	std::string CleanDisplayName(std::string_view name)
	{
		std::string out;
		for (const char c : name)
		{
			const auto u = static_cast<unsigned char>(c);
			const bool space = c == ' ' || c == '\t' || c == '\r' || c == '\n';
			if (space)
			{
				if (!out.empty() && out.back() != ' ')
					out += ' ';
			}
			else if (u >= 0x20 && u != 0x7F)
				out += c;
		}
		if (out.size() > 40)
		{
			size_t cut = 40;
			while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80)
				cut--;
			out.resize(cut);
		}
		while (!out.empty() && out.back() == ' ')
			out.pop_back();
		return out;
	}

	GhostNames GhostNames::Load(const fs::path& mapFolder)
	{
		GhostNames names;
		names.file = mapFolder / kNamesFile;
		std::error_code ec;
		if (!fs::exists(names.file, ec))
		{
			names.unreadable = static_cast<bool>(ec);
			return names;
		}
		names.stamp = FileStamp(names.file);
		std::ifstream in(names.file, std::ios::binary | std::ios::ate);
		const auto length = in.tellg();
		if (!in || length < 0 || length > 8 * 1024 * 1024 || names.stamp.empty())
		{
			names.unreadable = true;
			names.stamp.clear();
			return names;
		}
		std::string text(static_cast<size_t>(length), '\0');
		in.seekg(0);
		if (!in.read(text.data(), length) || FileStamp(names.file) != names.stamp)
		{
			names.unreadable = true;
			names.stamp.clear();
			return names;
		}
		const nlohmann::json j = nlohmann::json::parse(text, nullptr, false);
		if (j.is_discarded() || !j.is_object() || !j.contains("names") || !j.at("names").is_array())
		{
			names.unreadable = true;
			return names;
		}
		names.document = j;
		for (const nlohmann::json& e : j.at("names"))
		{
			const GhostKey key = KeyOf(e);
			const std::string name = CleanDisplayName(e.contains("name") && e.at("name").is_string() ? e.at("name").get<std::string>() : "");
			if (key.runId.empty() || name.empty() || (e.contains("player") && !e.at("player").is_string()) || names.Get(key))
			{
				names.unknown.push_back(e);
				continue;
			}
			names.Set(key, name);
		}
		return names;
	}

	std::optional<std::string> GhostNames::Get(const GhostKey& key) const
	{
		for (const Entry& e : entries)
			if (e.key == key)
				return e.name;
		return std::nullopt;
	}

	std::string GhostNames::Label(const GhostKey& key, std::string_view fallback) const
	{
		const auto name = Get(key);
		return name ? *name : std::string(fallback);
	}

	bool GhostNames::Set(const GhostKey& key, std::string_view name)
	{
		const std::string clean = CleanDisplayName(name);
		if (clean.empty())
			return Remove(key);
		for (Entry& e : entries)
			if (e.key == key)
			{
				if (e.name == clean)
					return false;
				e.name = clean;
				return true;
			}
		entries.push_back({ key, clean });
		return true;
	}

	bool GhostNames::Remove(const GhostKey& key)
	{
		const auto before = entries.size();
		std::erase_if(entries, [&key](const Entry& e) { return e.key == key; });
		return entries.size() != before;
	}

	bool GhostNames::Uncertain(const GhostKey& key) const
	{
		if (unreadable) return true;
		for (const auto& row : unknown)
			if (KeyOf(row) == key) return true;
		return false;
	}

	bool GhostNames::Save() const
	{
		std::error_code ec;
		fs::create_directories(file.parent_path(), ec);
		if (ec || (stamp.empty() ? (fs::exists(file, ec) || ec) : FileStamp(file) != stamp)) return false;
		if (unreadable)
		{
			// Keep earlier backups too if a second file becomes unreadable.
			for (unsigned i = 1; ; ++i)
			{
				fs::path bad = file;
				bad += i == 1 ? ".bad" : std::format(".bad.{}", i);
				if (fs::copy_file(file, bad, fs::copy_options::none, ec))
					break;
				if (ec != std::errc::file_exists || i >= 1000)
					return false;
			}
		}
		// Preserve unknown rows and extension fields during unrelated edits.
		auto j = document.is_object() ? document : nlohmann::json::object();
		if (!j.contains("note")) j["note"] = "Ghost names set in Rings ++. Keep this file.";
		auto list = nlohmann::json::array();
		for (const Entry& e : entries)
		{
			nlohmann::json row = nlohmann::json::object();
			if (document.is_object())
				for (const auto& original : document.at("names"))
					if (KeyOf(original) == e.key) { row = original; break; }
			row["player"] = e.key.player;
			row["run_id"] = e.key.runId;
			row["name"] = e.name;
			list.push_back(std::move(row));
		}
		for (const auto& row : unknown) list.push_back(row);
		j["names"] = std::move(list);
		std::string text;
		try
		{
			text = j.dump(2);
		}
		catch (const nlohmann::json::type_error&)
		{
			return false; // Invalid UTF-8 in the new name. Keep the old file.
		}
		if (text.size() > 8 * 1024 * 1024) return false;
		fs::path tmp = file;
		tmp += std::format(".{}.{}.tmp", GetCurrentProcessId(), GetTickCount64());
		HANDLE out = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (out == INVALID_HANDLE_VALUE) return false;
		DWORD written{};
		const bool flushed = WriteFile(out, text.data(), static_cast<DWORD>(text.size()), &written, nullptr)
			&& written == text.size() && FlushFileBuffers(out);
		const bool closed = CloseHandle(out);
		const bool changed = stamp.empty() ? (fs::exists(file, ec) || ec) : FileStamp(file) != stamp;
		if (!closed || !flushed || changed || !MoveFileExW(tmp.c_str(), file.c_str(),
			MOVEFILE_WRITE_THROUGH | (stamp.empty() ? 0 : MOVEFILE_REPLACE_EXISTING)))
		{
			fs::remove(tmp, ec);
			return false;
		}
		stamp = FileStamp(file);
		unreadable = false;
		return true;
	}

	RenameOutcome RenameGhost(const fs::path& mapFolder, const GhostKey& key, std::string_view newName)
	{
		RenameOutcome outcome;
		if (key.runId.empty())
		{
			outcome.error = "This ghost has no run id, so it cannot be renamed.";
			return outcome;
		}
		GhostNames names = GhostNames::Load(mapFolder);
		outcome.name = CleanDisplayName(newName);
		if (names.Uncertain(key))
		{
			outcome.error = "Could not save the new name. Cannot verify the existing entry in names.json. The file was left unchanged.";
			return outcome;
		}
		if (names.Set(key, outcome.name) && !names.Save())
		{
			outcome.error = "Could not save the new name to names.json.";
			return outcome;
		}
		outcome.ok = true;
		return outcome;
	}

	std::string DeleteQuestion(std::string_view label)
	{
		return std::format("Delete the ghost \"{}\"? The file goes to the Recycle Bin. The run stays in your CSVs and stats.", label);
	}

	DeleteOutcome DeleteGhost(const fs::path& mapFolder, const fs::path& file, const GhostKey& expected, std::string_view stamp, std::string_view map)
	{
		DeleteOutcome outcome;
		std::error_code ec;
		const std::string name = PathText(file.filename());
		const bool ghost = name.size() > 8 && name.ends_with(".rlghost");
		if (!ghost || !InGhostFolder(mapFolder, file))
		{
			outcome.error = "Only a saved ghost in this map's runs or imported folder can be deleted.";
			return outcome;
		}
		if (!fs::is_regular_file(file, ec))
		{
			outcome.error = "The ghost file is already gone.";
			return outcome;
		}
		const auto original = FileStamp(file);
		if (original.empty() || (!stamp.empty() && original != stamp))
		{
			outcome.error = "Recording changed or locked. Refresh runs and try again.";
			return outcome;
		}
		const auto header = ReadGhostHeader(file);
		if (!map.empty() && header.value("map", "") != map)
		{
			outcome.error = "The recording belongs to another map.";
			return outcome;
		}
		outcome.key = KeyOf(header);
		if (!expected.empty() && outcome.key != expected)
		{
			outcome.error = "The recording changed. Refresh runs and try again.";
			return outcome;
		}
		// Keep the original name for Shell restore. Deny writes during the
		// operation and check the actual Shell target again in PreDeleteItem.
		struct Pin { HANDLE h; ~Pin() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); } };
		Pin pin{ CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr) };
		if (pin.h == INVALID_HANDLE_VALUE || FileStamp(file) != original || !SendToRecycleBin(file, original))
		{
			outcome.error = "Could not move the ghost to the Recycle Bin. Close any program using the file and refresh runs.";
			return outcome;
		}
		outcome.ok = true;
		if (!outcome.key.runId.empty())
		{
			GhostNames names = GhostNames::Load(mapFolder);
			if (names.Uncertain(outcome.key) || (names.Remove(outcome.key) && !names.Save()))
				outcome.error = "The ghost was deleted but its name could not be removed from names.json.";
		}
		return outcome;
	}

	std::string SelectionAfterDelete(const std::string& selected, const std::string& deletedId)
	{
		return !deletedId.empty() && selected == deletedId ? std::string{} : selected;
	}

	GhostKey SelectionAfterDelete(const GhostKey& selected, const GhostKey& deleted)
	{
		if (selected.player != deleted.player) return selected;
		return SelectionAfterDelete(selected.runId, deleted.runId).empty() ? GhostKey{} : selected;
	}

	std::string PickPb(const std::vector<PbCandidate>& runs, const std::function<bool(const std::string&)>& eligible)
	{
		const PbCandidate* best = nullptr;
		for (const PbCandidate& r : runs)
		{
			if (r.id.empty() || r.imported || !r.completed || !std::isfinite(r.totalTime) || r.totalTime <= 0)
				continue;
			if (eligible && !eligible(r.id))
				continue;
			if (!best || r.totalTime < best->totalTime || (r.totalTime == best->totalTime && r.id < best->id))
				best = &r;
		}
		return best ? best->id : std::string{};
	}
}
