#pragma once

#include <cstdint>

namespace rings
{
	// A training reset or confirmed player car replacement may rearm
	// only the same recording. Require two stable local car observations.
	struct ResetReplay
	{
		std::uint64_t binding = 0;
		std::uintptr_t oldCar = 0, localCar = 0;
		bool pending = false, returned = false;
		double settleUntil = 0;
		std::uintptr_t previousLocal = 0;
		std::uint64_t attempt = 0;

		void Arm()
		{
			previousLocal = attempt = 0;
			pending = true;
			returned = false;
			localCar = 0;
		}

		void Returned(double now)
		{
			if (!pending) return;
			returned = true;
			settleUntil = now + 0.6;
		}

		void AwaitReplacement(double now, std::uintptr_t car, std::uint64_t run)
		{
			Arm();
			previousLocal = car;
			attempt = run;
			Returned(now);
		}

		bool Observe(double now, std::uintptr_t local, bool clear)
		{
			if (!pending || !returned || now < settleUntil || !clear || !local || local == oldCar || local == previousLocal)
			{
				localCar = 0;
				return false;
			}
			const bool stable = localCar == local;
			localCar = local;
			return stable;
		}
	};

	enum class Setup { AwaitController, AwaitPlayer, VerifyLoadout };
	enum class SpawnAction { Cancel, Wait, GuardAI, SubmitLoadout, Finish };

	constexpr SpawnAction NextSpawnAction(Setup phase, bool expired, bool hasController, bool hasPlayer)
	{
		if (expired) return SpawnAction::Cancel;
		if (!hasController) return SpawnAction::Wait;
		if (phase == Setup::AwaitController) return SpawnAction::GuardAI;
		if (!hasPlayer) return SpawnAction::Wait;
		return phase == Setup::AwaitPlayer ? SpawnAction::SubmitLoadout : SpawnAction::Finish;
	}
}
