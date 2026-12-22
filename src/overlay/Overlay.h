#pragma once

#include "bakkesmod/wrappers/canvaswrapper.h"
#include "bakkesmod/wrappers/cvarmanagerwrapper.h"
#include "run/RunTracker.h"

#include <memory>

namespace rings
{
	struct OverlayLayout
	{
		Vector2F position{}, extent{};
		float scale = 1.f;
		static constexpr float textScale = 1.7f, rowHeight = 24.f, padding = 8.f;
		static LinearColor Background() { return LinearColor(20, 20, 20, 170); }
	};

	// The on-screen panel: map, level, deaths, run time, and two labelled splits:
	// the level split (this level's time against the PB run, gold splits or the ghost
	// being raced) and the cumulative split (run time against the PB run's, or the
	// ghost's, at the same level). Position is a fraction of the screen and size a
	// multiplier, so the layout holds at any resolution (same as Wall Dash Coach).
	class Overlay
	{
	public:
		void RegisterCvars(const std::shared_ptr<CVarManagerWrapper>& cvarManager);
		OverlayLayout Draw(CanvasWrapper& canvas, const OverlayInfo& info);

	private:
		std::shared_ptr<bool> enabled = std::make_shared<bool>(true);
		std::shared_ptr<float> x = std::make_shared<float>(0.01f);
		std::shared_ptr<float> y = std::make_shared<float>(0.30f);
		std::shared_ptr<float> size = std::make_shared<float>(1.f);
		std::shared_ptr<bool> showLevelSplit = std::make_shared<bool>(true);
		std::shared_ptr<bool> showTotalSplit = std::make_shared<bool>(true);
	};
}
