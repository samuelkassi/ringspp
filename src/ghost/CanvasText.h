#pragma once

#include <string>
#include <string_view>

namespace rings
{
	// Reserve a control byte for a square drawn by the canvas. User control bytes
	// are stripped, so a literal question mark is still ordinary text.
	inline constexpr char kNameSquare = '\x1f';
	inline std::string CanvasText(std::string_view utf8, bool romanize = true)
	{
		// U+00C0 to U+00FF.
		static constexpr const char* latin1[64] = {
			"A", "A", "A", "A", "A", "A", "AE", "C", "E", "E", "E", "E", "I", "I", "I", "I",
			"D", "N", "O", "O", "O", "O", "O", "x", "O", "U", "U", "U", "U", "Y", "Th", "ss",
			"a", "a", "a", "a", "a", "a", "ae", "c", "e", "e", "e", "e", "i", "i", "i", "i",
			"d", "n", "o", "o", "o", "o", "o", "/", "o", "u", "u", "u", "u", "y", "th", "y" };
		// U+0100 to U+017F, one base letter each.
		static constexpr std::string_view latinA =
			"AaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGgGgGgHhHhIiIiIiIiIiIiJjKkkLlLlLlLlLlNnNnNnnNnOoOoOoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";
		static_assert(latinA.size() == 128);
		// U+0410 to U+044F: А to Я, then а to я.
		static constexpr const char* cyrillic[64] = {
			"A", "B", "V", "G", "D", "E", "Zh", "Z", "I", "Y", "K", "L", "M", "N", "O", "P",
			"R", "S", "T", "U", "F", "Kh", "Ts", "Ch", "Sh", "Shch", "'", "Y", "'", "E", "Yu", "Ya",
			"a", "b", "v", "g", "d", "e", "zh", "z", "i", "y", "k", "l", "m", "n", "o", "p",
			"r", "s", "t", "u", "f", "kh", "ts", "ch", "sh", "shch", "'", "y", "'", "e", "yu", "ya" };
		static constexpr const char* greekUpper[25] = {
			"A", "V", "G", "D", "E", "Z", "I", "Th", "I", "K", "L", "M", "N", "X", "O", "P",
			"R", "", "S", "T", "Y", "F", "Ch", "Ps", "O" };
		static constexpr const char* greekLower[25] = {
			"a", "v", "g", "d", "e", "z", "i", "th", "i", "k", "l", "m", "n", "x", "o", "p",
			"r", "s", "s", "t", "y", "f", "ch", "ps", "o" };

		std::string out;
		out.reserve(utf8.size());
		size_t i = 0;
		while (i < utf8.size())
		{
			const unsigned char lead = static_cast<unsigned char>(utf8[i]);
			if (lead < 0x80)
			{
				if (lead >= 0x20 && lead != 0x7F)
					out += static_cast<char>(lead);
				++i;
				continue;
			}
			// Decode one sequence; invalid bytes get a square.
			int length = lead >= 0xF0 && lead < 0xF5 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC2 && lead < 0xE0 ? 2 : 0;
			if (lead >= 0xF5)
				length = 0;
			char32_t cp = length == 2 ? lead & 0x1F : length == 3 ? lead & 0x0F : lead & 0x07;
			bool ok = length > 0 && i + length <= utf8.size();
			for (int k = 1; ok && k < length; ++k)
			{
				const unsigned char next = static_cast<unsigned char>(utf8[i + k]);
				ok = (next & 0xC0) == 0x80;
				cp = (cp << 6) | (next & 0x3F);
			}
			if (ok && ((length == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) || (length == 4 && (cp < 0x10000 || cp > 0x10FFFF))))
				ok = false; // overlong or surrogate
			if (!ok)
			{
				out += kNameSquare;
				++i;
				continue;
			}
			i += length;
			if (cp < 0xA0)
				continue; // C1 controls
			if (cp == 0x200B || cp == 0x200C || cp == 0x200D || cp == 0xFEFF)
				continue;
			if (!romanize)
				out += kNameSquare;
			else if (cp >= 0x300 && cp <= 0x36F)
				continue; // combining accents
			else if (cp >= 0xC0 && cp <= 0xFF)
				out += latin1[cp - 0xC0];
			else if (cp >= 0x100 && cp <= 0x17F)
				out += latinA[cp - 0x100];
			else if (cp >= 0x410 && cp <= 0x44F)
				out += cyrillic[cp - 0x410];
			else if (cp == 0x401)
				out += 'E'; // Ё
			else if (cp == 0x451)
				out += 'e'; // ё
			else if (cp >= 0x391 && cp <= 0x3A9 && cp != 0x3A2)
				out += greekUpper[cp - 0x391];
			else if (cp >= 0x3B1 && cp <= 0x3C9)
				out += greekLower[cp - 0x3B1];
			else if (cp >= 0x386 && cp <= 0x3CE && cp != 0x387 && cp != 0x38B && cp != 0x38D)
			{
				// Greek letters with accents: the letter without them.
				switch (cp)
				{
				case 0x386: out += 'A'; break;
				case 0x388: out += 'E'; break;
				case 0x389: out += 'I'; break;
				case 0x38A: case 0x3AA: out += 'I'; break;
				case 0x38C: case 0x38F: out += 'O'; break;
				case 0x38E: case 0x3AB: out += 'Y'; break;
				case 0x3AC: out += 'a'; break;
				case 0x3AD: out += 'e'; break;
				case 0x3AE: out += 'i'; break;
				case 0x390: case 0x3AF: case 0x3CA: out += 'i'; break;
				case 0x3B0: case 0x3CB: case 0x3CD: out += 'y'; break;
				case 0x3CC: out += 'o'; break;
				case 0x3CE: out += 'o'; break;
				default: out += kNameSquare; break;
				}
			}
			else if (cp == 0xA0 || (cp >= 0x2000 && cp <= 0x200A))
				out += ' ';
			else if (cp >= 0x2010 && cp <= 0x2015)
				out += '-';
			else if (cp == 0x2018 || cp == 0x2019)
				out += '\'';
			else if (cp == 0x201C || cp == 0x201D)
				out += '"';
			else
				out += kNameSquare;
		}
		return out;
	}
}
