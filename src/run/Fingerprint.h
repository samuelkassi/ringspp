#pragma once

#include "bakkesmod/wrappers/kismet/SequenceWrapper.h"

namespace rings
{
	// What a map's Kismet looks like, counted the same way as the discovery tool:
	// every object in the main sequence and all its nested sequences. The counts are
	// the same on every load of a map and differ between maps (Stage 5 findings), so
	// they identify a map however it was loaded.
	struct Fingerprint
	{
		int variables = 0; // int, float, bool, string, vector, object and object list variables
		int objects = 0;   // all sequence objects, variables included
	};

	Fingerprint MeasureFingerprint(SequenceWrapper main);
}
