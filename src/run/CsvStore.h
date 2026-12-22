#pragma once

#include <charconv>
#include <cmath>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace rings::csv
{
	using Row = std::vector<std::string>;
	using Rows = std::vector<Row>;
	struct Pending { std::string file, line; };

	// Decimal seconds in CSV columns. Only imports and threshold controls accept m:ss.
	template<class T> bool Number(std::string_view text, T& out)
	{
		if (text.empty() || text.front() == '.' || text.back() == '.' ||
			text.find_first_not_of("0123456789.") != text.npos) return false;
		T value{};
		const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
		if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
			!std::isfinite(value) || value > 1000000000) return false;
		out = value;
		return true;
	}

	inline std::optional<double> Clock(std::string_view text)
	{
		double seconds{};
		const auto colon = text.find(':');
		if (colon == text.npos)
		{
			if (!Number(text, seconds)) return {};
		}
		else
		{
			int minutes{};
			auto tail = text.substr(colon + 1);
			if (!Number(text.substr(0, colon), minutes) || tail.substr(0, tail.find('.')).size() != 2 ||
				!Number(tail, seconds) || seconds >= 60) return {};
			seconds += minutes * 60.0;
		}
		if (seconds <= 0 || seconds > 1000000000) return {};
		return seconds;
	}

	// Disk entry points throw on invalid or unavailable input. The tracker holds its
	// previous results and retries without pruning or replacing uncertain history.
	std::string AttemptId(const std::string& localSecond);
	Rows Parse(std::string_view file, std::string_view bytes);
	struct History { Rows levels, ends, imports; };
	History ReadHistory(const std::filesystem::path& folder);
	void Publish(const std::filesystem::path& path, std::string_view bytes, bool replace);
	void SwitchFolder(const std::filesystem::path& source, const std::filesystem::path& destination);
	void SavePending(const std::filesystem::path& journal, const std::filesystem::path& folder,
		const std::vector<Pending>& pending);
	void RestorePending(const std::filesystem::path& journal, std::filesystem::path& folder,
		std::vector<Pending>& pending);
	void Commit(const std::filesystem::path& folder, const Pending& row);
}
