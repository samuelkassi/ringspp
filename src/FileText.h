#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <filesystem>
#include <string>
#include <string_view>

namespace rings::text
{
	inline bool Valid(std::string_view value)
	{
		return value.empty() || (value.size() <= INT_MAX && value.find('\0') == value.npos &&
			MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0) > 0);
	}

	inline std::string Prefix(std::string_view value, size_t bytes)
	{
		if (!Valid(value)) return {};
		if (value.size() <= bytes) return std::string(value);
		while (bytes && (static_cast<unsigned char>(value[bytes]) & 0xc0) == 0x80) --bytes;
		return std::string(value.substr(0, bytes));
	}

	inline std::string Path(const std::filesystem::path& path)
	{
		try
		{
			const auto encoded = path.u8string();
			return { encoded.begin(), encoded.end() };
		}
		catch (const std::system_error&) { return {}; }
	}
}
