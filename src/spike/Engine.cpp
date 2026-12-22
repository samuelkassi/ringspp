#include "pch.h"
#include "spike/Engine.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <format>
#include <map>

namespace rings::ue
{
	namespace
	{
		constexpr std::uintptr_t kIndexOffset = 0x38;
		constexpr std::uintptr_t kOuterOffset = 0x40;
		constexpr std::uintptr_t kNameOffset = 0x48;
		constexpr std::uintptr_t kClassOffset = 0x50;

		std::uintptr_t objectsData = 0;
		int objectsCount = 0;
		std::uintptr_t objectsArray = 0; // address of the TArray, re-read for the count
		std::uintptr_t namesArray = 0;
		std::uintptr_t nameTextOffset = 0;
		bool namesWide = true;
		using ProcessEventFn = void (*)(void* object, void* function, void* params, void* result);
		ProcessEventFn processEvent = nullptr;
		bool ready = false;
		std::map<std::string, std::uintptr_t> functionCache;
		std::map<std::string, int> nameCache, objectSlots;

		// Guarded copy: false instead of a crash when the memory is not readable.
		bool SafeRead(std::uintptr_t address, void* out, size_t size)
		{
			if (address < 0x10000)
				return false;
			__try
			{
				std::memcpy(out, reinterpret_cast<const void*>(address), size);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}

		template <typename T>
		bool Read(std::uintptr_t address, T& out)
		{
			return SafeRead(address, &out, sizeof(T));
		}

		std::uintptr_t ReadPtr(std::uintptr_t address)
		{
			std::uintptr_t value = 0;
			return Read(address, value) ? value : 0;
		}

		DWORD faultCode = 0;
		std::uintptr_t faultAddress = 0;

		int NoteFault(EXCEPTION_POINTERS* e)
		{
			faultCode = e->ExceptionRecord->ExceptionCode;
			faultAddress = reinterpret_cast<std::uintptr_t>(e->ExceptionRecord->ExceptionAddress);
			return EXCEPTION_EXECUTE_HANDLER;
		}

		bool GuardedCall(ProcessEventFn fn, std::uintptr_t object, std::uintptr_t function, void* params)
		{
			__try
			{
				fn(reinterpret_cast<void*>(object), reinterpret_cast<void*>(function), params, nullptr);
				return true;
			}
			__except (NoteFault(GetExceptionInformation()))
			{
				return false;
			}
		}

		// Text of a name list entry, wide or narrow, up to 255 characters.
		bool EntryText(std::uintptr_t entry, std::uintptr_t offset, bool wide, std::string& out)
		{
			out.clear();
			for (int i = 0; i < 255; i++)
			{
				if (wide)
				{
					wchar_t c = 0;
					if (!Read(entry + offset + i * 2, c))
						return false;
					if (c == 0)
						return true;
					if (c > 0x7F)
						return false; // names used here are plain ASCII
					out += static_cast<char>(c);
				}
				else
				{
					char c = 0;
					if (!Read(entry + offset + i, c))
						return false;
					if (c == 0)
						return true;
					out += c;
				}
			}
			return false;
		}

		struct Section
		{
			std::uintptr_t start, size;
		};

		std::vector<Section> WritableSections()
		{
			std::vector<Section> out;
			const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
			const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
			for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, s++)
				if (s->Characteristics & IMAGE_SCN_MEM_WRITE)
					out.push_back({ base + s->VirtualAddress, s->Misc.VirtualSize });
			return out;
		}

		// A TArray<UObject*> at `at` that holds `object` at its own index and `object2` at its own.
		bool LooksLikeObjects(std::uintptr_t at, std::uintptr_t object, std::uintptr_t object2)
		{
			struct { std::uintptr_t data; int count, max; } a{};
			if (!Read(at, a) || a.data < 0x10000 || a.count < 1000 || a.count > 50'000'000 || a.max < a.count)
				return false;
			for (const std::uintptr_t o : { object, object2 })
			{
				int index = -1;
				if (!Read(o + kIndexOffset, index) || index < 0 || index >= a.count || ReadPtr(a.data + index * 8ull) != o)
					return false;
			}
			return true;
		}

		// A TArray<FNameEntry*> whose names 0 and 1 are "None" and "ByteProperty", as in every UE3 game.
		bool LooksLikeNames(std::uintptr_t at)
		{
			struct { std::uintptr_t data; int count, max; } a{};
			if (!Read(at, a) || a.data < 0x10000 || a.count < 1000 || a.count > 50'000'000 || a.max < a.count)
				return false;
			const std::uintptr_t e0 = ReadPtr(a.data), e1 = ReadPtr(a.data + 8);
			if (!e0 || !e1)
				return false;
			for (std::uintptr_t offset = 0x8; offset <= 0x28; offset += 4)
				for (const bool wide : { true, false })
				{
					std::string t0, t1;
					if (EntryText(e0, offset, wide, t0) && t0 == "None" && EntryText(e1, offset, wide, t1) && t1 == "ByteProperty")
					{
						nameTextOffset = offset;
						namesWide = wide;
						return true;
					}
				}
			return false;
		}

		std::string ModuleOf(std::uintptr_t address)
		{
			HMODULE module = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(address), &module))
				return {};
			wchar_t path[MAX_PATH]{};
			GetModuleFileNameW(module, path, MAX_PATH);
			std::string text;
			for (const wchar_t* p = path; *p; p++)
				text += static_cast<char>(std::tolower(static_cast<unsigned char>(*p < 128 ? *p : '?')));
			return text;
		}

		// Follows the jumps a hook puts at the start of a function (up to 4), and
		// returns where they end. The same address if it does not start with a jump.
		std::uintptr_t FollowJumps(std::uintptr_t address)
		{
			for (int hop = 0; hop < 4; hop++)
			{
				std::uint8_t b[14]{};
				if (!SafeRead(address, b, sizeof(b)))
					break;
				if (b[0] == 0xE9)
				{
					std::int32_t rel;
					std::memcpy(&rel, b + 1, 4);
					address = address + 5 + rel;
				}
				else if (b[0] == 0xFF && b[1] == 0x25)
				{
					std::int32_t rel;
					std::memcpy(&rel, b + 2, 4);
					address = ReadPtr(address + 6 + rel);
				}
				else if (b[0] == 0x48 && b[1] == 0xB8 && b[10] == 0xFF && b[11] == 0xE0)
					std::memcpy(&address, b + 2, 8);
				else
					break;
			}
			return address;
		}
	}

	bool Ready() { return ready; }

	int ObjectCount()
	{
		int count = 0;
		return objectsArray && Read(objectsArray + 8, count) ? count : 0;
	}

	std::uintptr_t ObjectAt(int index)
	{
		const std::uintptr_t data = ReadPtr(objectsArray);
		return data && index >= 0 ? ReadPtr(data + index * 8ull) : 0;
	}

	std::uintptr_t Outer(std::uintptr_t object)
	{
		return object ? ReadPtr(object + kOuterOffset) : 0;
	}

	std::string NameAtIndex(int index)
	{
		struct { std::uintptr_t data; int count, max; } names{};
		if (!namesArray || !Read(namesArray, names) || !names.data || index < 0 || index >= names.count)
			return {};
		const auto entry = ReadPtr(names.data + index * 8ull);
		std::string text;
		if (!entry || !EntryText(entry, nameTextOffset, namesWide, text))
			return {};
		return text;
	}

	std::string Name(std::uintptr_t object)
	{
		int index = -1, number = 0;
		if (!namesArray || !object || !Read(object + kNameOffset, index) || !Read(object + kNameOffset + 4, number))
			return {};
		const std::uintptr_t data = ReadPtr(namesArray);
		const std::uintptr_t entry = data && index >= 0 ? ReadPtr(data + index * 8ull) : 0;
		std::string text;
		if (!entry || !EntryText(entry, nameTextOffset, namesWide, text))
			return {};
		return number > 0 ? std::format("{}_{}", text, number - 1) : text;
	}

	std::string ClassName(std::uintptr_t object)
	{
		return object ? Name(ReadPtr(object + kClassOffset)) : std::string();
	}

	std::string FullName(std::uintptr_t object)
	{
		std::string path = Name(object);
		int depth = 0;
		for (std::uintptr_t o = Outer(object); o && depth < 16; o = Outer(o), depth++)
			path = Name(o) + "." + path;
		return ClassName(object) + " " + path;
	}

	void RememberObject(int index, const std::string& fullName)
	{
		objectSlots[fullName] = index;
	}

	std::uintptr_t FindObject(const std::string& fullName)
	{
		const int count = ObjectCount();
		if (const auto it = objectSlots.find(fullName); it != objectSlots.end())
		{
			const auto object = it->second < count ? ObjectAt(it->second) : 0;
			if (object && FullName(object) == fullName) return object;
			objectSlots.erase(it);
		}
		// The last part of the name first: it rules out almost every object cheaply.
		const size_t dot = fullName.find_last_of(". ");
		const std::string last = dot == std::string::npos ? fullName : fullName.substr(dot + 1);
		for (int i = 0; i < count; i++)
		{
			const std::uintptr_t o = ObjectAt(i);
			if (o && Name(o) == last && FullName(o) == fullName)
			{
				RememberObject(i, fullName);
				return o;
			}
		}
		return 0;
	}

	int FindName(const std::string& name)
	{
		if (const auto it = nameCache.find(name); it != nameCache.end())
			return it->second;
		struct { std::uintptr_t data; int count, max; } a{};
		if (!namesArray || !Read(namesArray, a))
			return -1;
		for (int i = 0; i < a.count; i++)
		{
			const std::uintptr_t entry = ReadPtr(a.data + i * 8ull);
			std::string text;
			if (entry && EntryText(entry, nameTextOffset, namesWide, text) && text == name)
			{
				nameCache[name] = i;
				return i;
			}
		}
		// Names may arrive later during map loading.
		return -1;
	}

	bool Init(std::uintptr_t knownObject, std::vector<std::string>& report)
	{
		ready = false;
		processEvent = nullptr;
		objectsArray = namesArray = 0;
		functionCache.clear();
		nameCache.clear();
		objectSlots.clear();
		const std::uintptr_t knownClass = ReadPtr(knownObject + kClassOffset);
		if (!knownObject || !knownClass)
		{
			report.push_back("no live object to start from (load a map first).");
			return false;
		}

		// 1. Object and name lists: scan the game's own writable memory for them.
		for (const Section& s : WritableSections())
			for (std::uintptr_t at = s.start; at + 16 <= s.start + s.size; at += 8)
			{
				if (!objectsArray && LooksLikeObjects(at, knownObject, knownClass))
					objectsArray = at;
				if (!namesArray && LooksLikeNames(at))
					namesArray = at;
				if (objectsArray && namesArray)
					break;
			}
		const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
		report.push_back(objectsArray ? std::format("object list found at game+0x{:X}, {} objects.", objectsArray - base, ObjectCount())
			: "object list NOT found (the object layout may have changed).");
		report.push_back(namesArray ? std::format("name list found at game+0x{:X}, text at +0x{:X} ({}).", namesArray - base,
			nameTextOffset, namesWide ? "wide" : "narrow") : "name list NOT found.");
		if (!objectsArray || !namesArray)
			return false;
		report.push_back(std::format("the player's car is {} (class {}).", FullName(knownObject), ClassName(knownObject)));

		// 2. ProcessEvent: the vtable entry that BakkesMod has hooked (its code
		// jumps into BakkesMod). BakkesMod hooks ProcessEvent to run plugin hooks.
		const std::uintptr_t vtable = ReadPtr(knownObject);
		std::vector<int> hooked;
		for (int i = 0; i < 160; i++)
		{
			const std::uintptr_t fn = ReadPtr(vtable + i * 8ull);
			if (!fn)
				break;
			const std::uintptr_t end = FollowJumps(fn);
			if (end != fn && ModuleOf(end).find("bakkes") != std::string::npos)
				hooked.push_back(i);
		}
		std::string list;
		for (const int i : hooked)
			list += std::format(" {}", i);
		report.push_back(std::format("vtable entries hooked by BakkesMod:{}", list.empty() ? " none" : list));
		// 67 is ProcessEvent in this game build: tested in game on 10 Dec 2026 (a call to
		// Actor.SetHidden through it hid the ghost). BakkesMod hooks 76, which is the
		// script call function and faults when called like ProcessEvent. Used only
		// when the layout around it is the same as then.
		int index = -1;
		if (std::find(hooked.begin(), hooked.end(), 76) != hooked.end())
			index = 67;
		if (index < 0)
		{
			report.push_back("ProcessEvent NOT confirmed, nothing will be called.");
			return false;
		}
		processEvent = reinterpret_cast<ProcessEventFn>(ReadPtr(vtable + index * 8ull));
		if (!processEvent) return false;
		report.push_back(std::format("ProcessEvent: vtable entry {}.", index));
		ready = true;
		return true;
	}

	bool Call(std::uintptr_t object, const std::string& functionFullName, void* params)
	{
		auto live = [](std::uintptr_t address) {
			int index = -1;
			return address && Read(address + kIndexOffset, index) && index >= 0 &&
				index < ObjectCount() && ObjectAt(index) == address;
		};
		if (!ready || !processEvent || !live(object))
			return false;
		std::uintptr_t function = 0;
		if (const auto it = functionCache.find(functionFullName); it != functionCache.end() &&
			live(it->second) && FullName(it->second) == functionFullName)
			function = it->second;
		else
		{
			function = FindObject(functionFullName);
			if (!live(function)) return false;
			functionCache[functionFullName] = function;
		}
		if (!function)
			return false;
		return GuardedCall(processEvent, object, function, params);
	}
}

namespace rings::ue
{
	std::string LastFault()
	{
		if (!faultCode)
			return "no fault";
		const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
		const std::string module = ModuleOf(faultAddress);
		const size_t slash = module.find_last_of("\\/");
		return std::format("fault 0x{:08X} at {}", faultCode, module.empty() ? std::format("0x{:X}", faultAddress)
			: std::format("{}+0x{:X}", module.substr(slash + 1), faultAddress - (module.find("rocketleague.exe") != std::string::npos ? base
				: reinterpret_cast<std::uintptr_t>(GetModuleHandleA(module.substr(slash + 1).c_str())))));
	}

	std::vector<std::string> DescribeVtable(std::uintptr_t object, int from, int to)
	{
		std::vector<std::string> out;
		const std::uintptr_t vtable = ReadPtr(object);
		const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
		for (int i = from; i <= to; i++)
		{
			const std::uintptr_t fn = ReadPtr(vtable + i * 8ull);
			std::uint8_t b[8]{};
			SafeRead(fn, b, sizeof(b));
			const std::uintptr_t end = FollowJumps(fn);
			std::string module = ModuleOf(end);
			module = module.substr(module.find_last_of("\\/") + 1);
			out.push_back(std::format("vtable {}: game+0x{:X} bytes {:02X} {:02X} {:02X} {:02X} {:02X} {:02X}{}", i, fn - base,
				b[0], b[1], b[2], b[3], b[4], b[5], end != fn ? " -> jumps into " + (module.empty() ? std::string("unnamed memory") : module) : ""));
		}
		return out;
	}

	bool UseVtableEntry(std::uintptr_t object, int index)
	{
		const std::uintptr_t fn = ReadPtr(ReadPtr(object) + index * 8ull);
		if (!fn || !objectsArray || !namesArray)
			return false;
		processEvent = reinterpret_cast<ProcessEventFn>(fn);
		faultCode = 0;
		ready = true;
		return true;
	}
}

namespace rings::ue
{
	namespace
	{
		int offsetField = -1;   // where a property object keeps its offset
		int propertySize = -1;  // size of the base property object
		bool layoutTried = false;

		void FindLayout()
		{
			if (layoutTried)
				return;
			layoutTried = true;
			// Core.Object declares its own fields as properties, at offsets known
			// here: Outer at 0x40 and Class at 0x50.
			const std::uintptr_t outer = FindObject("ObjectProperty Core.Object.Outer");
			const std::uintptr_t cls = FindObject("ClassProperty Core.Object.Class");
			const std::uintptr_t objectClass = FindObject("Class Core.Object");
			if (!outer || !cls || !objectClass)
				return;
			for (int at = 0x60; at < 0x100; at += 4)
			{
				std::int32_t a = 0, b = 0;
				if (Read(outer + at, a) && Read(cls + at, b) && a == static_cast<std::int32_t>(kOuterOffset) && b == static_cast<std::int32_t>(kClassOffset))
				{
					offsetField = at;
					break;
				}
			}
			if (offsetField < 0)
				return;
			// An object property names the class it holds right after the base property.
			for (int at = offsetField + 4; at < 0x120; at += 4)
			{
				std::uintptr_t p = 0;
				if (Read(outer + at, p) && p == objectClass)
				{
					propertySize = at;
					break;
				}
			}
		}
	}

	bool ReadMemory(std::uintptr_t address, void* out, size_t size)
	{
		return SafeRead(address, out, size);
	}

	int PropertyOffset(const std::string& propertyFullName)
	{
		FindLayout();
		const std::uintptr_t p = offsetField >= 0 ? FindObject(propertyFullName) : 0;
		return KnownPropertyOffset(p);
	}

	int KnownPropertyOffset(std::uintptr_t p)
	{
		FindLayout();
		if (offsetField < 0)
			return -1;
		std::int32_t value = -1;
		return p && Read(p + offsetField, value) ? value : -1;
	}

	std::uint32_t BoolMask(const std::string& propertyFullName)
	{
		FindLayout();
		const std::uintptr_t p = propertySize >= 0 ? FindObject(propertyFullName) : 0;
		std::uint32_t mask = 0;
		if (!p || !Read(p + propertySize, mask))
			return 0;
		return mask && (mask & (mask - 1)) == 0 ? mask : 0; // one bit, or unknown
	}

	std::string LayoutReport()
	{
		FindLayout();
		return std::format("property offset field at +0x{:X}, base property size 0x{:X}", offsetField, propertySize);
	}

	std::uintptr_t LoadObject(const std::string& path, const std::string& classFullName,
		std::string* diagnostic)
	{
		const std::uintptr_t cls = FindObject(classFullName);
		const std::uintptr_t context = ObjectAt(0) ? FindObject("Class Core.Object") : 0;
		if (!cls || !context)
		{
			if (diagnostic)
				*diagnostic = !cls ? "class unavailable" : "engine context unavailable";
			return 0;
		}
		std::wstring wide(path.begin(), path.end());
		struct
		{
			const wchar_t* data;
			std::int32_t count, max;
			std::uintptr_t objectClass;
			std::uint32_t mayFail;
			std::uint32_t pad;
			std::uintptr_t result;
		} params{ wide.c_str(), static_cast<std::int32_t>(wide.size() + 1), static_cast<std::int32_t>(wide.size() + 1), cls, 1u, 0u, 0 };
		// A static function: any object can be the one it is called on.
		if (!Call(context, "Function Core.Object.DynamicLoadObject", &params))
		{
			if (diagnostic)
				*diagnostic = "DynamicLoadObject call failed";
			return 0;
		}
		if (diagnostic)
			*diagnostic = params.result ? "resolved" : "lookup returned null";
		return params.result;
	}
}
