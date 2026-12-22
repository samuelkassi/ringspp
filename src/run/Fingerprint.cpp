#include "pch.h"
#include "run/Fingerprint.h"

#include "bakkesmod/wrappers/includes.h"
#include "bakkesmod/wrappers/kismet/SequenceObjectWrapper.h"
#include "bakkesmod/wrappers/kismet/SequenceVariableWrapper.h"

#include <set>

namespace rings
{
	namespace
	{
		constexpr int kMaxSequenceDepth = 32; // same as discovery

		bool IsVariable(SequenceVariableWrapper& var)
		{
			return var.IsInt() || var.IsFloat() || var.IsBool() || var.IsString() || var.IsVector()
				|| var.IsObjectList() || var.IsActor();
		}

		void Walk(SequenceWrapper sequence, int depth, std::set<std::uintptr_t>& seen, Fingerprint& out)
		{
			if (sequence.IsNull() || depth > kMaxSequenceDepth || !seen.insert(sequence.memory_address).second)
				return;
			ArrayWrapper<SequenceObjectWrapper> objects = sequence.GetSequenceObjects();
			const int count = objects.Count();
			for (int i = 0; i < count; i++)
			{
				SequenceObjectWrapper object = objects.Get(i);
				if (object.IsNull())
					continue;
				out.objects++;
				SequenceVariableWrapper var(object.memory_address);
				if (IsVariable(var))
					out.variables++;
			}
			ArrayWrapper<SequenceWrapper> nested = sequence.GetNestedSequences();
			const int nestedCount = nested.Count();
			for (int i = 0; i < nestedCount; i++)
			{
				SequenceWrapper child = nested.Get(i);
				if (!child.IsNull())
					Walk(child, depth + 1, seen, out);
			}
		}
	}

	Fingerprint MeasureFingerprint(SequenceWrapper main)
	{
		Fingerprint fp;
		std::set<std::uintptr_t> seen;
		Walk(main, 0, seen, fp);
		return fp;
	}
}
