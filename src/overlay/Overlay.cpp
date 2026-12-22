#include "pch.h"
#include "overlay/Overlay.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <utility>
#include <vector>

namespace rings
{
	namespace
	{
		constexpr float kColumnGap = 14.f;

		const LinearColor kWhite(255, 255, 255, 255);
		const LinearColor kFaint(255, 255, 255, 150);
		const LinearColor kGreen(40, 200, 70, 255);
		const LinearColor kRed(230, 60, 60, 255);

		struct Cell
		{
			std::string text;
			LinearColor color;
		};
		using Row = std::vector<Cell>;

		// m:ss.s
		std::string Clock(double seconds)
		{
			const long long tenths = std::llround(std::max(0.0, seconds) * 10.0);
			return std::format("{}:{:02}.{}", tenths / 600, (tenths / 10) % 60, tenths % 10);
		}

		// +m:ss.s or -m:ss.s, the speedrun way of showing a split.
		std::string Delta(double seconds)
		{
			const long long tenths = std::llround(std::abs(seconds) * 10.0);
			const char sign = tenths == 0 ? '+' : (seconds < 0.0 ? '-' : '+');
			return std::format("{}{}:{:02}.{}", sign, tenths / 600, (tenths / 10) % 60, tenths % 10);
		}

		LinearColor DeltaColor(double seconds)
		{
			return seconds <= 0.0 ? kGreen : kRed;
		}

		// One split line: name, time, split and its label. A final split is coloured
		// green or red. A live one only shows once it is behind, since being ahead is
		// only known when the level is cleared.
		Row SplitRow(const std::string& name, double time, bool final, bool hasRef, double ref, const std::string& label)
		{
			Row row{ { name, kWhite }, { Clock(time), kWhite } };
			if (!hasRef)
			{
				row.push_back({ "", kFaint });
				row.push_back({ "(no " + label + " yet)", kFaint });
				return row;
			}
			const double delta = time - ref;
			if (final || delta > 0.0)
				row.push_back({ Delta(delta), DeltaColor(delta) });
			else
				row.push_back({ "", kFaint });
			row.push_back({ "(" + label + ")", kFaint });
			return row;
		}
	}

	void Overlay::RegisterCvars(const std::shared_ptr<CVarManagerWrapper>& cvarManager)
	{
		cvarManager->registerCvar("ringspp_overlay", "1", "Show the Rings ++ overlay", true, true, 0.f, true, 1.f).bindTo(enabled);
		cvarManager->registerCvar("ringspp_overlay_x", "0.01", "Overlay horizontal position, as a fraction of the screen", true, true, 0.f, true, 1.f).bindTo(x);
		cvarManager->registerCvar("ringspp_overlay_y", "0.30", "Overlay vertical position, as a fraction of the screen", true, true, 0.f, true, 1.f).bindTo(y);
		cvarManager->registerCvar("ringspp_overlay_size", "1", "Overlay size", true, true, 0.25f, true, 3.f).bindTo(size);
		cvarManager->registerCvar("ringspp_overlay_level_split", "1", "Show the level split line on the overlay", true, true, 0.f, true, 1.f).bindTo(showLevelSplit);
		cvarManager->registerCvar("ringspp_overlay_total_split", "1", "Show the cumulative split on the overlay (the run time stays)", true, true, 0.f, true, 1.f).bindTo(showTotalSplit);
	}

	OverlayLayout Overlay::Draw(CanvasWrapper& canvas, const OverlayInfo& info)
	{
		const Vector2 screenSize = canvas.GetSize();
		const Vector2F screen{ static_cast<float>(screenSize.X), static_cast<float>(screenSize.Y) };
		const float scale = screen.Y / 1080.f * *size;
		Vector2F pos{ *x * screen.X, *y * screen.Y };
		if (!*enabled || !info.mapLoaded)
			return { pos, {}, scale };
		const float textScale = OverlayLayout::textScale * scale;

		std::vector<Row> rows;
		rows.reserve(7);
		rows.push_back({ { info.map, kWhite } });

		// The splits of the level just cleared stay up for a few seconds, then the
		// next level's live values take over. After the run ends only the final ones show.
		const bool cleared = info.clearedLevel > 0;
		const std::string levelLabel = info.vsGhost ? "level split vs ghost" : info.levelVsGold ? "level split vs gold" : "level split";
		const std::string totalLabel = info.vsGhost ? "cumulative split vs ghost" : "cumulative split";
		if (info.running)
		{
			if (*showLevelSplit)
				rows.push_back({ { std::format("Deaths {}", info.deaths), kWhite } });
			else
				rows.push_back({ { std::format("Level {}   Deaths {}", info.level, info.deaths), kWhite } });
		}
		else
		{
			rows.push_back({ { info.resetNeedsReload ? "Map timer still running. Reload to restart." : "Waiting for level 1", kFaint } });
			if (info.runTime > 0.0 && !cleared)
				rows.push_back({ { "Last run " + Clock(info.runTime), kFaint } });
		}

		if (info.running || cleared)
		{
			if (*showLevelSplit)
			{
				if (cleared)
					rows.push_back(SplitRow(std::format("Level {}", info.clearedLevel), info.clearedLevelTime, true,
						info.hasClearedLevelSplit, info.clearedLevelTime - info.clearedLevelDelta, levelLabel));
				else
					rows.push_back(SplitRow(std::format("Level {}", info.level), info.levelTime, false,
						info.hasLevelRef, info.levelRef, levelLabel));
			}
			if (*showTotalSplit)
			{
				if (cleared)
					rows.push_back(SplitRow("Total", info.clearedTotal, true,
						info.hasClearedTotalSplit, info.clearedTotal - info.clearedTotalDelta, totalLabel));
				else
					rows.push_back(SplitRow("Total", info.runTime, false, info.hasTotalRef, info.totalRef, totalLabel));
			}
			else
				rows.push_back({ { "Total", kWhite }, { Clock(cleared && !info.running ? info.clearedTotal : info.runTime), kWhite } });
		}

		rows.push_back({ { info.hasPb ? "PB " + Clock(info.pbTime) : "No PB yet", kFaint } });
		// An imported PB has no level times, so the splits use the best logged run.
		if (info.vsGhost)
			rows.push_back({ { "Splits vs ghost " + Clock(info.ghostTime) + (info.ghostCompleted ? "" : " partial"), kFaint } });
		else
		{
			if (info.ghostFallback)
				rows.push_back({ { "Ghost splits unavailable, splits vs PB run", kFaint } });
			if (info.hasSplitRef && !info.splitRefIsPb)
				rows.push_back({ { "Splits vs " + Clock(info.splitRefTime), kFaint } });
		}

		// Rows with several cells line up in columns, single cell rows span the panel.
		const float gap = kColumnGap * scale;
		std::vector<float> columns;
		float width = 0.f;
		for (const Row& row : rows)
		{
			if (row.size() == 1)
			{
				width = std::max(width, canvas.GetStringSize(row[0].text, textScale, textScale).X);
				continue;
			}
			if (columns.size() < row.size())
				columns.resize(row.size(), 0.f);
			for (size_t i = 0; i < row.size(); i++)
				columns[i] = std::max(columns[i], canvas.GetStringSize(row[i].text, textScale, textScale).X);
		}
		float columnsWidth = 0.f;
		for (size_t i = 0; i < columns.size(); i++)
			columnsWidth += columns[i] + (i > 0 ? gap : 0.f);
		width = std::max(width, columnsWidth);

		const float pad = OverlayLayout::padding * scale;
		const float rowHeight = OverlayLayout::rowHeight * scale;
		// Keep the whole panel on screen at any position and size.
		const Vector2F box{ width + 2.f * pad, rowHeight * rows.size() + 2.f * pad };
		pos.X = std::clamp(pos.X, 0.f, std::max(0.f, screen.X - box.X));
		pos.Y = std::clamp(pos.Y, 0.f, std::max(0.f, screen.Y - box.Y));

		canvas.SetColor(OverlayLayout::Background());
		canvas.SetPosition(pos);
		canvas.FillBox(box);

		float textY = pos.Y + pad;
		for (const Row& row : rows)
		{
			float textX = pos.X + pad;
			for (size_t i = 0; i < row.size(); i++)
			{
				if (!row[i].text.empty())
				{
					canvas.SetColor(row[i].color);
					canvas.SetPosition(Vector2F{ textX, textY });
					canvas.DrawString(row[i].text, textScale, textScale, true);
				}
				if (row.size() > 1)
					textX += columns[i] + gap;
			}
			textY += rowHeight;
		}
		return { pos, box, scale };
	}
}
