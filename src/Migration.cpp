#include "pch.h"
#include "FileText.h"
#include "Migration.h"
#include "run/CsvStore.h"
#include <array>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <fstream>
#include <sstream>

namespace rings
{
	namespace
	{
		std::string Lower(std::string s)
		{
			for (char& c : s)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			return s;
		}

		std::string Trim(const std::string& s)
		{
			const auto first = s.find_first_not_of(" \t\r\n");
			if (first == std::string::npos)
				return {};
			const auto last = s.find_last_not_of(" \t\r\n");
			return s.substr(first, last - first + 1);
		}

		std::string Timestamp()
		{
			const auto now = std::chrono::zoned_time{ std::chrono::current_zone(), std::chrono::system_clock::now() };
			return std::format("{:%Y%m%d-%H%M%S}", std::chrono::floor<std::chrono::seconds>(now.get_local_time()));
		}
	}

	static bool EqualFiles(const std::filesystem::path& a, const std::filesystem::path& b)
	{
		std::ifstream left(a, std::ios::binary), right(b, std::ios::binary);
		if (!left || !right) return false;
		std::array<char, 16384> x{}, y{};
		do
		{
			left.read(x.data(), x.size());
			right.read(y.data(), y.size());
			if (left.gcount() != right.gcount() || !std::equal(x.begin(), x.begin() + left.gcount(), y.begin()))
				return false;
		} while (left && right);
		return left.eof() && right.eof() && !left.bad() && !right.bad();
	}

	FolderCopyResult CopyFolderContents(const std::filesystem::path& from, const std::filesystem::path& to)
	{
		namespace fs = std::filesystem;
		FolderCopyResult result;
		std::error_code error;
		fs::create_directories(to, error);
		if (error)
		{
			result.errors.push_back(std::format("could not create {}: {}", rings::text::Path(to), error.message()));
			return result;
		}
		for (fs::recursive_directory_iterator it(from, error), end; !error && it != end; it.increment(error))
		{
			const fs::path relative = fs::relative(it->path(), from, error);
			if (error)
				break;
			const fs::path target = to / relative;
			std::error_code fileError;
			if (it->is_directory(fileError))
			{
				fs::create_directories(target, fileError);
			}
			else if (fs::exists(target, fileError))
			{
				result.skipped++;
				continue;
			}
			else
			{
				fs::create_directories(target.parent_path(), fileError);
				if (!fileError)
				{
					auto stage = target;
					stage += csv::AttemptId(".copy-");
					fs::copy_file(it->path(), stage, fs::copy_options::none, fileError);
					if (!fileError)
					{
						if (!EqualFiles(it->path(), stage)) fileError = std::make_error_code(std::errc::io_error);
						else if (!MoveFileW(stage.c_str(), target.c_str()))
							fileError = std::error_code(GetLastError(), std::system_category());
						if (fileError) { std::error_code ignored; fs::remove(stage, ignored); }
						else ++result.copied;
					}
				}
			}
			if (fileError)
				result.errors.push_back(std::format("{}: {}", rings::text::Path(relative), fileError.message()));
		}
		if (error)
			result.errors.push_back(std::format("reading {}: {}", rings::text::Path(from), error.message()));
		return result;
	}

	std::map<std::string, std::string> ReadSavedCvars(const std::filesystem::path& configFile, const std::string& prefix)
	{
		std::map<std::string, std::string> values;
		std::ifstream in(configFile);
		std::string line;
		while (std::getline(in, line))
		{
			line = Trim(line);
			if (line.rfind(prefix, 0) != 0)
				continue;
			const auto space = line.find_first_of(" \t");
			if (space == std::string::npos)
				continue;
			const std::string name = line.substr(0, space);
			const auto open = line.find('"', space);
			if (open == std::string::npos)
				continue;
			// Read up to the closing quote, undoing \\ and \" escapes.
			std::string value;
			bool closed = false;
			for (size_t i = open + 1; i < line.size(); i++)
			{
				const char c = line[i];
				if (c == '\\' && i + 1 < line.size() && (line[i + 1] == '\\' || line[i + 1] == '"'))
				{
					value += line[++i];
					continue;
				}
				if (c == '"')
				{
					closed = true;
					break;
				}
				value += c;
			}
			if (closed)
				values[name] = value;
		}
		return values;
	}

	std::string NormalisePathValue(const std::string& value)
	{
		const size_t lead = std::min(value.find_first_not_of('\\'), value.size());
		std::string out = lead >= 2 ? "\\\\" : value.substr(0, lead);
		for (size_t i = lead; i < value.size(); i++)
			if (value[i] != '\\' || out.empty() || out.back() != '\\')
				out += value[i];
		return out;
	}

	bool ReplacePluginInPluginsCfg(const std::filesystem::path& pluginsCfg, const std::string& oldName,
		const std::string& newName, std::string& message)
	{
		namespace fs = std::filesystem;
		std::ifstream in(pluginsCfg, std::ios::binary);
		if (!in.is_open())
		{
			std::error_code ec;
			if (fs::exists(pluginsCfg, ec) || ec) message = "could not read plugins.cfg";
			return false;
		}
		std::stringstream buffer;
		buffer << in.rdbuf();
		if (in.bad() || buffer.bad()) { message = "could not read all of plugins.cfg"; return false; }
		in.close();

		std::vector<std::string> lines;
		{
			std::string line;
			std::istringstream text(buffer.str());
			while (std::getline(text, line))
			{
				if (!line.empty() && line.back() == '\r')
					line.pop_back();
				lines.push_back(line);
			}
		}

		const std::string oldLine = "plugin load " + Lower(oldName);
		const std::string newLine = "plugin load " + Lower(newName);
		bool hasOld = false;
		bool hasNew = false;
		for (const std::string& line : lines)
		{
			hasOld |= Lower(Trim(line)) == oldLine;
			hasNew |= Lower(Trim(line)) == newLine;
		}
		if (!hasOld)
			return false;

		std::string out;
		for (const std::string& line : lines)
		{
			if (Lower(Trim(line)) == oldLine)
			{
				if (hasNew)
					continue;
				out += newLine + "\n";
				hasNew = true;
				continue;
			}
			out += line + "\n";
		}

		std::error_code error;
		auto backup = pluginsCfg;
		backup += csv::AttemptId(".bak-" + Timestamp());
		fs::copy_file(pluginsCfg, backup, fs::copy_options::none, error);
		if (error)
		{
			message = std::format("could not back up {} ({}), so it was not changed", rings::text::Path(pluginsCfg), error.message());
			return false;
		}
		try { csv::Publish(pluginsCfg, out, true); }
		catch (const std::exception& e)
		{
			message = e.what();
			return false;
		}
		message = std::format("plugins.cfg now loads {} instead of {} (old file kept as {})", newName, oldName, rings::text::Path(backup.filename()));
		return true;
	}
}
