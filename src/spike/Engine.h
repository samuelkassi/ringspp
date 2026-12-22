#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Stage 9 research spike: direct access to the game's Unreal Engine 3 objects, for
// what the BakkesMod SDK does not offer (materials). Everything here is found at
// runtime from a known object, not from hard-coded addresses, and every raw read
// is guarded, so a game update makes Init fail instead of crashing the game.
//
// Object layout assumed (Rocket League, UE3, 64-bit):
//   0x00 vtable, 0x38 int32 index in the object list, 0x40 Outer, 0x48 FName, 0x50 Class
namespace rings::ue
{
	// Finds the object list, the name list and ProcessEvent, starting from a live
	// object (the player's car). `report` says what was found, line by line.
	bool Init(std::uintptr_t knownObject, std::vector<std::string>& report);
	bool Ready();

	int ObjectCount();
	std::uintptr_t ObjectAt(int index);
	std::string Name(std::uintptr_t object);       // the object's own name
	std::string NameAtIndex(int index);
	std::string ClassName(std::uintptr_t object);
	std::uintptr_t Outer(std::uintptr_t object);
	// "Class Package.Outer.Name", as BakkesMod writes function names.
	std::string FullName(std::uintptr_t object);
	std::uintptr_t FindObject(const std::string& fullName);
	// Game thread only. Store a slot hint, never a live object across frames.
	void RememberObject(int index, const std::string& fullName);
	// Index of a name in the name list, -1 if the game has no such name.
	int FindName(const std::string& name);

	// Calls a UnrealScript or native function through ProcessEvent. False if it
	// could not be called (not ready, function not found, or it faulted).
	bool Call(std::uintptr_t object, const std::string& functionFullName, void* params);

	// For the probe: why the last call failed, the vtable around ProcessEvent, and
	// calling through another vtable entry.
	std::string LastFault();
	std::vector<std::string> DescribeVtable(std::uintptr_t object, int from, int to);
	bool UseVtableEntry(std::uintptr_t object, int index);
}

namespace rings::ue
{
	// Reading object properties through the engine's own descriptions of them.
	bool ReadMemory(std::uintptr_t address, void* out, size_t size);
	// Where a property is in its object ("ByteProperty Engine.Material.BlendMode"), -1 if unknown.
	int PropertyOffset(const std::string& propertyFullName);
	int KnownPropertyOffset(std::uintptr_t property);
	// The bit of a bool property in its 32-bit field, 0 if unknown.
	std::uint32_t BoolMask(const std::string& propertyFullName);
	// What the two lookups above rest on, for the log.
	std::string LayoutReport();
	// Loads an object (and its package, if not loaded yet) by path, such as
	// "explosion_seasonten06.Materials.holo_icon_skel_MAT". 0 if it cannot be.
	std::uintptr_t LoadObject(const std::string& path, const std::string& classFullName,
		std::string* diagnostic = nullptr);
}
