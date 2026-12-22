#include "pch.h"
#include "ghost/GhostPlayback.h"
#include "ghost/CanvasText.h"
#include "ghost/GhostTimeline.h"
#include "ghost/GhostGuides.h"
#include "overlay/Overlay.h"
#include "spike/Engine.h"
#include "run/RunTracker.h"

#include "bakkesmod/wrappers/includes.h"
#include "bakkesmod/wrappers/items/ItemsWrapper.h"
#include "bakkesmod/core/bot_loadout_structs.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <stdexcept>
#include <unordered_set>

namespace rings
{
	namespace
	{
		const char* kGhostName = "RingsGhost";

		double Now()
		{
			using namespace std::chrono;
			return duration<double>(steady_clock::now().time_since_epoch()).count();
		}

		int LerpAngle(int a, int b, double t)
		{
			int d = (static_cast<unsigned>(b) - static_cast<unsigned>(a)) & 0xFFFFu;
			if (d > 0x7FFF)
				d -= 0x10000;
			return a + static_cast<int>(std::lround(d * t));
		}

		std::string Lower(std::string s)
		{
			for (char& c : s)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			return s;
		}
	}

	GhostPlayback::GhostPlayback(std::shared_ptr<GameWrapper> gw, std::shared_ptr<CVarManagerWrapper> cv,
		RunRecorder* recorder, RunTracker* tracker)
		: gameWrapper(std::move(gw)), recorder(recorder), tracker(tracker)
	{
		cv->registerCvar("ringspp_ghost_enabled", "0", "Race a recorded ghost", true, true, 0, true, 1).bindTo(enabled);
		cv->registerCvar("ringspp_ghost_deaths", "1", "Mark ghost deaths", true, true, 0, true, 1).bindTo(markers);
		cv->registerCvar("ringspp_ghost_path", "0", "Show upcoming ghost path", true, true, 0, true, 1).bindTo(pathLine);
		cv->registerCvar("ringspp_ghost_inputs", "0", "Show ghost inputs", true, true, 0, true, 1).bindTo(inputs);
		cv->registerCvar("ringspp_ghost_romanize", "1", "Romanize the ghost name instead of showing squares", true, true, 0, true, 1).bindTo(romanize);
		cv->registerCvar("ringspp_ghost_tag", "1", "Show the ghost name, finish time and gap", true, true, 0, true, 1).bindTo(tag);
		cv->registerCvar("ringspp_ghost_boost", "1", "Show recorded boost", true, true, 0, true, 1).bindTo(boostTrail);
		cv->registerCvar("ringspp_ghost_trail", "12", "Ghost boost choice", true, true, 1, true, 16).bindTo(boost);
		cv->registerCvar("ringspp_ghost_rgb", "65535", "Ghost colour as RGB", true, true, 0, true, 16777215).bindTo(rgb);
		cv->registerCvar("ringspp_ghost_opacity", "40", "Ghost opacity", true, true, 0, true, 100).bindTo(opacity);
		cv->registerCvar("ringspp_ghost_fade", "500", "Fade distance in uu", true, true, 0, true, 5000).bindTo(fadeDistance);
	}

	void GhostPlayback::Status(const std::string& text)
	{
		std::lock_guard lock(menuMutex);
		menu.status = text;
	}

	void GhostPlayback::Select(const std::string& map, const Key& id, const std::string& stamp)
	{
		if (map != tracker->PlaybackMap() || (!id.empty() && (!paths.contains(id) || paths.at(id).stamp != stamp)))
			return;
		if (selections[map] == id) return;
		selections[map] = id;
		Refresh();
		retryAt = 0;
		std::lock_guard lock(menuMutex);
		menu.selected = id;
	}

	void GhostPlayback::Export(const std::string& map, const Key& id, const std::string& stamp)
	{
		// Resolve the original selection on the game thread, including a PB
		// selected before Refresh. Never export a different run on a map change.
		const auto it = paths.find(id);
		if (map == tracker->PlaybackMap() && it != paths.end() && !stamp.empty() && it->second.stamp == stamp)
			recorder->Share(RunRecorder::ShareAction::Export, it->second.path, { map, id, stamp });
		else
			Status("Recording unavailable. Refresh runs and try again.");
	}

	void GhostPlayback::OnDeleted(const RunRecorder::GhostTarget& target)
	{
		auto& selected = selections[target.map];
		selected = library::SelectionAfterDelete(selected, target.key);
		if (target.map != tracker->PlaybackMap()) return;
		paths.erase(target.key);
		Refresh();
		if (loaded == target.key || retiredId == target.key)
		{
			tracker->ClearRacedGhost();
			tracker->EnableGhostComparison(false);
		}
	}

	void GhostPlayback::Catalogue(bool off, double now)
	{
		const bool requested = pickerRequested.exchange(false);
		if (previouslyOff != off || revision != tracker->GhostRevision())
		{
			previouslyOff = off;
			revision = tracker->GhostRevision();
			Refresh();
		}
		const auto& map = tracker->PlaybackMap();
		try
		{
			if (scan.valid())
			{
				if (scan.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
				auto result = scan.get();
				if (requestedGeneration == generation && binding == tracker->PlaybackBinding())
				{
					missingReported = false;
					paths = std::move(result.paths);
					names = std::move(result.names);
					pb = std::move(result.pb);
					prepared = std::move(result.prepared);
					retryAt = 0;
					Menu updated;
					updated.map = map;
					updated.selected = selections[map];
					updated.best = pb;
					updated.choices = std::move(result.choices);
					if (!loaded.empty())
					{
						const auto label = names.Label(loaded, loaded.player.empty() ? "Ghost" : loaded.player);
						if (label != player)
						{
							player = label;
							tagParts.clear();
							if (!queued && !suspended) updated.status = player + "  " + duration;
						}
					}
					std::lock_guard lock(menuMutex);
					if (updated.status.empty()) updated.status = menu.status;
					menu = std::move(updated);
				}
			}
			if (now < refreshAt || (off && !requested)) return;
			const auto& fp = tracker->PlaybackFingerprint();
			playback::Request request{ recorder->Root() / RunRecorder::MapId(map), map,
				fp.variables, fp.objects, tracker->StartGateY(), tracker->EligibleRecordings(),
				selections[map], pb, paths.contains(pb) ? paths.at(pb).stamp : std::string{},
				!off && (worldGhost.empty() || replay.pending) && loaded.empty() };
			requestedGeneration = generation;
			// A single owned future bounds outstanding work. Its destructor joins
			// on unload. Only value snapshots cross the thread boundary.
			scan = std::async(std::launch::async, playback::Scan, std::move(request));
			refreshAt = std::numeric_limits<double>::infinity();
		}
		catch (const std::exception&)
		{
			refreshAt = now + 5;
			Status("Cannot read the recording list. Retrying shortly.");
		}
	}

	void GhostPlayback::Load(const Key& id)
	{
		if (scan.valid() || std::isfinite(refreshAt)) return;
		if (!prepared || prepared->id != id)
		{
			Status("Recording unavailable or damaged. Choose another run.");
			retryAt = Now() + 30;
			refreshAt = retryAt;
			return;
		}
		const auto& file = paths.at(id);
		if (library::FileStamp(file.path) != file.stamp ||
			(selections[tracker->PlaybackMap()].empty() && !tracker->EligibleGhost(id.runId)))
		{
			Refresh();
			return;
		}
		if (!replay.pending) Stop();
		auto server = gameWrapper->GetCurrentGameState();
		if (!server) return;
		auto cars = server.GetCars();
		for (int i = 0; i < cars.Count(); ++i)
		{
			auto car = cars.Get(i);
			if (!car.IsNull() && car.GetOwnerName().starts_with(kGhostName))
			{
				retryAt = Now() + 1;
				Status("Previous ghost still present. Reload the map if this continues.");
				return;
			}
		}
		retryAt = Now() + 30;
		try
		{
			imported = file.imported;
			run = std::move(prepared->run);
			deathFrames = std::move(prepared->deaths);
			playbackOffset = prepared->offset;
			refreshAt = retryAt;
			player = names.Label(id, id.player.empty() ? "Ghost" : id.player);
			tagParts.clear();
			const auto& result = run.header.at("result");
			duration = GhostTime(result.value("total_time", run.frames.back().time));
			if (!result.value("completed", false)) duration += " partial";
			if ((run.header.contains("speed_trigger_start") && !run.header["speed_trigger_start"].is_boolean()) ||
				(run.header.contains("speed_ramp_start") && !run.header["speed_ramp_start"].is_boolean()))
				throw std::runtime_error("Invalid start marker");
			const auto& body = run.header.at("loadout").at("body");
			if (!body.is_number_integer() || body < 1 || body > INT_MAX)
				throw std::runtime_error("Missing recorded body");
			if (imported)
			{
				auto items = gameWrapper->GetItemsWrapper();
				if (!items) throw std::runtime_error("Items unavailable");
				auto product = items.GetProduct(body.get<int>());
				if (!product || !product.GetSlot() || product.GetSlot().GetSlotIndex() != 0)
				{
					Status("This ghost's car body is unavailable. Choose another run.");
					return;
				}
			}
		}
		catch (const std::exception&)
		{
			Status("Cannot read this recording. Choose another run.");
			return;
		}
		auto me = gameWrapper->GetLocalCar();
		std::vector<std::string> report;
		if (me.IsNull() || (!ue::Ready() && !ue::Init(me.memory_address, report)))
		{
			Status("Ghost materials unavailable on this game build.");
			return;
		}
		loaded = id;
		refreshAt = std::numeric_limits<double>::infinity();
		retryAt = 0;
		// Imported files are playback only, even when a local run has the same ID.
		tracker->EnableGhostComparison(!imported);
		referenceStamp = paths.at(id).stamp;
		LOG("Rings ++: ghost {} loaded for {} ({} frames).", loaded.runId, tracker->PlaybackMap(), run.frames.size());
		if (!imported)
			tracker->SetRacedGhost(tracker->PlaybackMap(), std::move(prepared->splits));
		prepared.reset();
		// A late selection cannot display any frames after the recording ends.
		if (tracker->Running() && tracker->RunTimeNow() + playbackOffset > run.frames.back().time)
		{
			LOG("Rings ++: skipping expired ghost {} until the next run.", id.runId);
			RetireRecording();
			return;
		}
		SpawnCar();
	}

	CarWrapper GhostPlayback::OwnedCar()
	{
		auto server = gameWrapper->GetCurrentGameState();
		if (!server || server.memory_address != spawnWorld || !gameWrapper->IsInFreeplay())
			return CarWrapper(0);
		auto cars = server.GetCars();
		const auto local = gameWrapper->GetLocalCar().memory_address;
		for (int i = 0; i < cars.Count(); ++i)
		{
			auto car = cars.Get(i);
			if (car.IsNull() || car.memory_address == local ||
				(ghostAddress && car.memory_address != ghostAddress) || car.GetOwnerName() != botName)
				continue;
			auto ai = car.GetAIController();
			if (controller && ai.memory_address != controller) continue;
			if (playerEntry && !cleanupPending && car.GetPRI().memory_address != playerEntry) continue;
			return car;
		}
		return CarWrapper(0);
	}

	CarWrapper GhostPlayback::Ghost()
	{
		if (!ghostAddress || !binding || binding != tracker->PlaybackBinding())
			return CarWrapper(0);
		return OwnedCar();
	}

	void GhostPlayback::SpawnCar()
	{
		auto server = gameWrapper->GetCurrentGameState();
		if (!server || !binding || binding != tracker->PlaybackBinding() ||
			!gameWrapper->IsInFreeplay() || !ue::Ready()) return;
		if (!worldGhost.empty())
		{
			// Consume the exception only at the actual spawn. No selection
			// change, failed setup or lost actor can use this path.
			if (!replay.pending || !replay.returned || !SameRecording(loaded) ||
				replay.localCar == 0 || replay.localCar != gameWrapper->GetLocalCar().memory_address ||
				!OldGhostGone())
			{
				Stop();
				Status("Ghost unavailable. Reload the map.");
				return;
			}
			LOG("Rings ++: restarting the same ghost after confirmed {} cleanup.",
				replay.previousLocal ? "demolition" : "reset");
			ghostAddress = controller = playerEntry = 0;
			retiredId = {};
			queued = false;
			suspended = false;
		}
		replay = {};
		lastLocalCar = gameWrapper->GetLocalCar().memory_address;
		Status("Preparing " + player + "  " + duration);
		waiting = true;
		setup = Setup::AwaitController;
		spawnDeadline = Now() + 3;
		worldGhost = loaded;
		spawnWorld = server.memory_address;
		// SpawnBot returns void. Use a per-request name and pin each identity as it arrives.
		botName = std::format("{}{:08x}", kGhostName, static_cast<unsigned>(GetTickCount64()));
		LOG("Rings ++: requesting ghost {} for {}.", botName, loaded.runId);
		server.SpawnBot(run.header.at("loadout").value("body", 23), botName);
	}

	void GhostPlayback::FindSpawnedCar()
	{
		if (submittingLoadout) return;
		auto car = OwnedCar();
		if (!car.IsNull()) ghostAddress = car.memory_address;
		auto ai = car.IsNull() ? AIControllerWrapper(0) : car.GetAIController();
		const auto pri = ai.IsNull() || setup == Setup::AwaitController ? PriWrapper(0) : car.GetPRI();
		const auto action = NextSpawnAction(setup, Now() >= spawnDeadline, !ai.IsNull(), pri.memory_address != 0);
		if (action == SpawnAction::Cancel)
		{
			Stop();
			Status("Ghost unavailable. Reload the map.");
			return;
		}
		if (action == SpawnAction::Wait) return;
		if (action == SpawnAction::GuardAI)
		{
			controller = ai.memory_address;
			setup = Setup::AwaitPlayer;
			ai.DoNothing();
			car = Ghost();
			if (waiting && !car.IsNull())
			{
				car.SetHidden2(1);
				car.SetbFrozen(1);
				CollisionOff(car);
			}
			return;
		}
		if (action == SpawnAction::SubmitLoadout)
		{
			playerEntry = pri.memory_address;
			struct ResetSubmission { bool& busy; ~ResetSubmission() { busy = false; } } reset{ submittingLoadout };
			submittingLoadout = true;
			PrepareLoadout(car);
			return;
		}
		// Reacquired the same car, controller and PRI one tick after SetBotLoadout.
		car.SetHidden2(1);
		car.SetbFrozen(1);
		car.SetVelocity(Vector{ 0, 0, 0 });
		CollisionOff(car);
		collisionAt = restoreAt = Now() + 0.5;
		collisionPass = 0;
		flatCursor = flatLimit = 0;
		restoreAttempts = 4;
		waiting = false;
	}

	void GhostPlayback::SetVisible(CarWrapper car, bool visible)
	{
		if (!visible)
		{
			boosting = false;
			gap.reset();
			nextGap = 0;
		}
		const bool hide = !visible;
		if (hiddenNow != hide)
		{
			car.SetHidden2(hide ? 1 : 0);
			hiddenNow = hide;
		}

		// A frozen bot can miss vehicle input. Reconcile the actual component
		// with the same request even when visibility did not change. Never
		// retain a component across a loadout rebuild or a training reset.
		const bool want = WantsBoost();
		const bool sustained = boostRequested && want;
		boostRequested = want;
		auto component = car.GetBoostComponent();
		if (component.IsNull() || component.GetbRemovedFromCar() ||
			component.GetCar().memory_address != car.memory_address) return;

		const bool active = component.GetbActive() != 0;
		if (sustained && !boostReported)
		{
			boostReported = true;
			LOG("Rings ++: ghost boost choice {}, active on next frame {}, amount {:.3f}.",
				activeBoost, active, component.GetCurrentBoostAmount());
		}
		// The recording already accounts for any limits on the original car.
		// Do not let the bot's separate tank cut a recorded pulse short.
		if (want)
		{
			const float capacity = component.GetMaxBoostAmount();
			if (capacity > 0.f && component.GetCurrentBoostAmount() < capacity * 0.1f)
				component.SetCurrentBoostAmount(capacity);
		}
		// SetActive dispatches the change to the car's effects. Writing the
		// bActive bit alone would skip the activation transition.
		if (active != want) component.SetActive(want ? 1 : 0);
	}

	// Applying a second loadout can leave the previous trail and duplicate
	// accessories. Pick the style once per car. Boost visibility stays live.
	void GhostPlayback::PrepareLoadout(CarWrapper car)
	{
		flat = {};
		boosting = false;
		gap.reset();
		car.SetHidden2(1);
		hiddenNow = true;
		boostRequested = boostReported = false;
		activeBoost = std::clamp(*boost, 1, 16);
		ApplyLoadout(car);
	}

	void GhostPlayback::ApplyLoadout(CarWrapper car)
	{
		const int body = run.header.at("loadout").value("body", 23);
		BotLoadoutData data;
		data.products = { { 0, body }, { 2, 386 } };
		auto items = gameWrapper->GetItemsWrapper();
		if (items)
		{
			const bool standard = activeBoost <= 14;
			const std::string target = standard ? "standard" : activeBoost == 15 ? "dev boost" : "gold rush";
			auto products = items.GetAllProducts();
			for (int i = 0; i < products.Count(); ++i)
			{
				auto product = products.Get(i);
				if (!product) continue;
				auto slot = product.GetSlot();
				if (!slot || slot.GetSlotIndex() != 3) continue;
				const auto label = Lower(product.GetLabel().ToString());
				const auto full = Lower(product.GetLongLabel().ToString());
				if (standard ? (!product.IsPaintable() || (label != target && full != target)) :
					(label != target && full.find(target) == std::string::npos))
					continue;
				data.products[3] = product.GetID();
				if (standard)
					data.product_attributes[3].push_back({ BotLoadoutData::Attribute::Type::PAINT, activeBoost });
				break;
			}
		}
		car = Ghost();
		if (!waiting || car.IsNull()) return;
		PriWrapper pri = car.GetPRI();
		if (pri.IsNull() || pri.memory_address != playerEntry)
		{
			LOG("Rings ++: the ghost has no player entry, loadout not applied.");
			return;
		}
		const int productId = data.products.contains(3) ? data.products.at(3) : 0;
		if (!productId) LOG("Rings ++: boost lookup failed, no boost product submitted.");
#pragma warning(suppress : 4996) // SetBotLoadout is experimental in the SDK.
		gameWrapper->SetBotLoadout(pri, data);
		// Only a returned SDK call starts verification. A lost wrapper stays
		// in AwaitPlayer until the same identity returns or setup times out.
		if (waiting && setup == Setup::AwaitPlayer && playerEntry == pri.memory_address)
			setup = Setup::VerifyLoadout;
	}

	void GhostPlayback::CollisionOff(CarWrapper car)
	{
		car.SetbCollideActors(0);
		car.SetbBlockActors(0);
		car.SetbCollideWorld(0);
		car.SetBlockRigidBody(0);
		PrimitiveComponentWrapper c = car.GetCollisionComponent();
		if (!c.IsNull())
		{
			c.SetCollideActors(0);
			c.SetBlockActors(0);
			c.SetBlockRigidBody(0);
			c.SetBlockRigidBody2(0);
			for (unsigned char ch = 0; ch < 32; ++ch)
				c.SetRBCollidesWithChannel(ch, 0);
			c.SetRBChannel2(31);
			c.SetbDisableAllRigidBody(1);
		}
		car.SetbIgnoreRigidBodyPawns(1);
	}

	const GhostFrame* GhostPlayback::FrameAt(double t, GhostFrame& out) const
	{
		t += playbackOffset;
		const auto& f = run.frames;
		if (f.empty())
			return nullptr;
		if (t <= f.front().time)
			return &f.front();
		if (t >= f.back().time)
			return &f.back();
		const auto it = std::upper_bound(f.begin(), f.end(), t, [](double v, const GhostFrame& g) { return v < g.time; });
		const GhostFrame& b = *it;
		const GhostFrame& a = *(it - 1);
		const double resume = a.time + b.pauseBefore;
		if (t < resume)
		{
			out = a;
			out.time = t;
			out.flags &= ~(GhostFlag::BoostHeld | GhostFlag::BoostActive);
			for (int i = 0; i < 3; ++i)
				out.velocity[i] = out.angularVelocity[i] = 0.f;
			return &out;
		}
		const double span = b.time - resume;
		// Missing physics samples are not a trajectory. Resume at the next
		// recorded pose rather than playing a long jump through the course.
		if (span > 0.1 && t > resume) return nullptr;
		const double k = span > 0 ? (t - resume) / span : 0.0;
		// A respawn is a jump: no blending across it.
		const double dx = b.location[0] - a.location[0], dy = b.location[1] - a.location[1], dz = b.location[2] - a.location[2];
		if (dx * dx + dy * dy + dz * dz > 1000.0 * 1000.0)
			return k < 0.5 ? &a : &b;
		out = a;
		out.time = t;
		for (int i = 0; i < 3; i++)
		{
			out.location[i] = static_cast<float>(a.location[i] + (b.location[i] - a.location[i]) * k);
			out.velocity[i] = static_cast<float>(a.velocity[i] + (b.velocity[i] - a.velocity[i]) * k);
			out.angularVelocity[i] = static_cast<float>(a.angularVelocity[i] + (b.angularVelocity[i] - a.angularVelocity[i]) * k);
			out.rotation[i] = LerpAngle(a.rotation[i], b.rotation[i], k);
		}
		return &out;
	}

	static float ProximityFactor(float distance, float radius)
	{
		if (radius <= 0.f)
			return 1.f;
		const float t = std::clamp((distance / radius - 0.2f) / 0.8f, 0.f, 1.f);
		return t * t * (3.f - 2.f * t);
	}

	// The two Touch events feed the timer's Start and End actions directly.
	// See the map export links in the round 3 notes. Never invoke either action.
	void GhostPlayback::ArmSpeedTimer()
	{
		speedProbe = {};
		const auto sequence = tracker->SpeedSequence();
		if (!gameWrapper->IsInFreeplay() || !sequence || tracker->Running())
		{
			LOG("Rings ++ timer probe: load Speed Rings 3 and arm at spawn before starting.");
			return;
		}
		auto main = gameWrapper->GetMainSequence();
		auto car = gameWrapper->GetLocalCar();
		std::vector<std::string> report;
		if (main.memory_address != sequence || car.IsNull() ||
			(!ue::Ready() && !ue::Init(car.memory_address, report)))
		{
			LOG("Rings ++: timer unavailable. Using ramp and reset timing.");
			return;
		}
		SpeedProbe p;
		auto objects = main.GetSequenceObjects();
		for (int i = 0; i < objects.Count(); ++i)
		{
			const auto obj = objects.Get(i).memory_address;
			const auto name = ue::Name(obj);
			if (name == "SeqEvent_Touch_5" && ue::ClassName(obj) == "SeqEvent_Touch")
				p.start = i;
			if (name == "SeqEvent_Touch_242" && ue::ClassName(obj) == "SeqEvent_Touch")
				p.finish = i;
		}
		// Only read fields whose type and layout the running engine confirms.
		p.countOffset = ue::PropertyOffset("IntProperty Engine.SequenceEvent.TriggerCount");
		p.timeOffset = ue::PropertyOffset("FloatProperty Engine.SequenceEvent.ActivationTime");
		if (p.start < 0 || p.finish < 0 || (p.countOffset <= 0 && p.timeOffset <= 0))
		{
			LOG("Rings ++: timer events unavailable. Using ramp and reset timing.");
			return;
		}
		p.sequence = sequence;
		speedProbe = p;
		WatchSpeedTimer();
		if (speedProbe.sequence)
			LOG("Rings ++: Speed Rings 3 trigger timing active.");
	}

	void GhostPlayback::WatchSpeedTimer()
	{
		auto& p = speedProbe;
		const auto sequence = tracker->SpeedSequence();
		auto main = gameWrapper->GetMainSequence();
		if (!gameWrapper->IsInFreeplay() || !sequence || sequence != p.sequence || main.memory_address != sequence)
		{
			p = {};
			return;
		}
		auto objects = main.GetSequenceObjects();
		auto touch = [&](int index, const char* name, SpeedProbe::Touch& t) {
			if (index < 0 || index >= objects.Count())
				return false;
			const auto obj = objects.Get(index).memory_address;
			return obj && ue::Name(obj) == name
				&& (p.countOffset <= 0 || ue::ReadMemory(obj + p.countOffset, &t.count, sizeof(t.count)))
				&& (p.timeOffset <= 0 || ue::ReadMemory(obj + p.timeOffset, &t.time, sizeof(t.time)))
				&& std::isfinite(t.time);
		};
		SpeedProbe::Touch start, finish;
		if (!touch(p.start, "SeqEvent_Touch_5", start) || !touch(p.finish, "SeqEvent_Touch_242", finish))
		{
			LOG("Rings ++: timer events unreadable. Falling back to ramp and reset timing.");
			p = {};
			return;
		}
		auto changed = [](SpeedProbe::Touch a, SpeedProbe::Touch b) {
			return a.count != b.count || a.time != b.time;
		};
		// The tracker consumes these edges with the next viewport sample.
		if (p.sampled && changed(start, p.startTouch))
			tracker->QueueSpeedTouch(true);
		if (p.sampled && changed(finish, p.endTouch))
			tracker->QueueSpeedTouch(false);
		p.startTouch = start;
		p.endTouch = finish;
		p.sampled = true;
	}
	void GhostPlayback::Stop()
	{
		replay = {};
		retiredId = {};
		tracker->ClearRacedGhost();
		RemoveActor();
	}

	void GhostPlayback::RetireRecording()
	{
		// The player can still be racing this run after its final frame.
		// Keep the times, including missing levels in partial recordings.
		waitForNextRun = true;
		retiredId = loaded;
		// Expiry alone cannot spawn a bot. Remember the verified owner for
		// a subsequent manual reset, including after a short partial run.
		if (ghostAddress && loaded == worldGhost) replay = { binding, ghostAddress };
		replay.pending = false;
		RemoveActor();
		if (!queued) Status("Recording finished. Reset training to race again.");
	}

	void GhostPlayback::DrainCancelledSpawn()
	{
		if (!cleanupPending) return;
		auto server = gameWrapper->GetCurrentGameState();
		if (!server || server.memory_address != spawnWorld || !gameWrapper->IsInFreeplay()) return;

		auto car = OwnedCar();
		if (!car.IsNull())
		{
			ghostAddress = car.memory_address;
			// A detached controller may leave this bot in the world until travel.
			car.SetHidden2(1);
			hiddenNow = true;
			SetVisible(car, false);
			car.SetbFrozen(1);
			CollisionOff(car);
			auto ai = car.GetAIController();
			if (!ai.IsNull() && (!controller || ai.memory_address == controller))
			{
				cleanupPending = false;
				ghostAddress = 0;
				server.RemovePlayer(ai);
				return;
			}
		}

		// Training can detach or replace the pawn before this callback. Only
		// remove the original controller, reacquired from this world's roster.
		// Never construct a wrapper from a saved address or claim a new pawn.
		if (!controller || !playerEntry || botName.empty()) return;
		auto players = server.GetPlayers();
		auto local = gameWrapper->GetPlayerController();
		if (local.IsNull() || local.memory_address == controller) return;
		for (int i = 0; i < players.Count(); ++i)
		{
			auto candidate = players.Get(i);
			if (candidate.memory_address != controller) continue;
			auto pri = candidate.GetPlayerReplicationInfo();
			if (pri.memory_address != playerEntry || !pri.GetbBot() ||
				pri.GetPlayerName().ToString() != botName) return;
			cleanupPending = false;
			ghostAddress = 0;
			LOG("Rings ++: retiring detached ghost controller {}.", botName);
			server.RemovePlayer(candidate);
			return;
		}
	}

	void GhostPlayback::RemoveActor()
	{
		// Cancel outstanding retries before removing the actor.
		loaded = {};
		suspended = false;
		cleanupPending = cleanupPending || waiting || ghostAddress;
		waiting = false;
		flat = {};
		gap.reset();
		nextGap = retryAt = 0;
		hiddenNow = true;
		boosting = false;
		restoreAttempts = 0;
		DrainCancelledSpawn();
		if (cleanupPending)
		{
			LOG("Rings ++: waiting for verified cleanup of {}. Reload the map.", botName);
			Status("Ghost cleanup pending. Reload the map.");
		}
		deathFrames.clear();
		guidesLive = false;
		run = {};
	}

	void GhostPlayback::LeaveMap()
	{
		// World teardown owns the old car. Discard references without touching it.
		departing = binding;
		worldGhost = {};
		lastLocalCar = 0;
		waiting = cleanupPending = false;
		spawnWorld = controller = playerEntry = 0;
		botName.clear();
		queued = false;
		// Map reload travels to a new world without calling PlayerResetTraining.
		// A finish belongs to the old world even if Draw missed its final frame.
		seenFinishes = tracker->FinishedRuns();
		afterFinish = false;
		ghostAddress = 0;
		Stop();
		binding = timerBinding = 0;
		speedProbe = {};
		wasRunning = false;
		paths.clear();
		pb = {};
		Refresh();
		std::lock_guard lock(menuMutex);
		menu = {};
	}

	bool GhostPlayback::SameRecording(const Key& id) const
	{
		const auto it = paths.find(id);
		return binding && binding == replay.binding && binding == tracker->PlaybackBinding() &&
			(!replay.previousLocal || (tracker->Running() && tracker->RunGeneration() == replay.attempt)) &&
			!id.empty() && id == worldGhost && it != paths.end() && it->second.imported == imported &&
			!referenceStamp.empty() && it->second.stamp == referenceStamp;
	}

	bool GhostPlayback::OldGhostGone()
	{
		if (cleanupPending || waiting || ghostAddress || submittingLoadout || departing ||
			!gameWrapper->IsInFreeplay()) return false;
		auto server = gameWrapper->GetCurrentGameState();
		if (!server || server.memory_address != spawnWorld) return false;
		auto local = gameWrapper->GetLocalCar();
		if (local.IsNull()) return false;
		bool foundLocal = false;
		auto cars = server.GetCars();
		for (int i = 0; i < cars.Count(); ++i)
		{
			auto car = cars.Get(i);
			if (car.IsNull()) continue;
			if (car.memory_address == replay.oldCar || car.GetOwnerName().starts_with(kGhostName)) return false;
			if (car.memory_address == local.memory_address) foundLocal = true;
		}
		if (!foundLocal) return false;
		auto players = server.GetPlayers();
		for (int i = 0; i < players.Count(); ++i)
		{
			auto c = players.Get(i);
			if (!c.IsNull() && c.memory_address == controller) return false;
		}
		auto entries = server.GetPRIs();
		for (int i = 0; i < entries.Count(); ++i)
		{
			auto pri = entries.Get(i);
			if (!pri.IsNull() && (pri.memory_address == playerEntry ||
				(pri.GetbBot() && pri.GetPlayerName().ToString() == botName))) return false;
		}
		return true;
	}

	void GhostPlayback::QueueReplay(const Key& id)
	{
		retiredId = id;
		if (imported) tracker->ClearRacedGhost();
		RemoveActor();
		Refresh();
		if (!cleanupPending) Status("Resuming ghost after respawn.");
	}

	void GhostPlayback::AfterReset()
	{
		replay.Returned(Now());
	}

	void GhostPlayback::OnReset()
	{
		// Free Play asserts if the bot is present during the native reset.
		if (!binding) return;
		// A finished partial stays finished while the same attempt continues.
		if (tracker->Running() && waitForNextRun && loaded.empty()) return;
		if (replay.previousLocal) replay.previousLocal = 0;
		if (!loaded.empty() && loaded == worldGhost && !submittingLoadout)
			replay = { binding, ghostAddress };
		const auto& selected = selections[tracker->PlaybackMap()];
		const Key wanted = selected.empty() ? pb : selected;
		if (SameRecording(wanted) && !submittingLoadout &&
			library::FileStamp(paths.at(wanted).path) == referenceStamp)
		{
			replay.Arm();
			QueueReplay(wanted);
		}
		else Stop();
		waitForNextRun = false;
		seenFinishes = tracker->FinishedRuns();
		afterFinish = false; // the tag shows again at the spawn
		resetUntil = Now() + 0.6;
	}

	bool GhostPlayback::OnVehicleInput(CarWrapper car, void* params)
	{
		if (!ghostAddress || car.memory_address != ghostAddress || !params ||
			car.GetOwnerName() != botName || car.memory_address == gameWrapper->GetLocalCar().memory_address)
			return false;
		auto& input = *static_cast<ControllerInput*>(params);
		input = ControllerInput{};
		if (WantsBoost())
			input.ActivateBoost = input.HoldingBoost = 1;
		return true;
	}

	// Sample the switch before a level clear or timer touch can cache a split.
	void GhostPlayback::BeforeTrackerFrame()
	{
		if (!binding || binding != tracker->PlaybackBinding())
			return;
		if (!departing && speedProbe.sequence && timerBinding == tracker->SpeedTimerBinding())
			WatchSpeedTimer();
		// A new selection is loaded after the tracker samples this frame.
		// Never label a clear with the previous recording in the meantime.
		const auto& selected = selections[tracker->PlaybackMap()];
		const auto& reference = retiredId.empty() ? loaded : retiredId;
		const auto& wanted = selected.empty() ? pb : selected;
		tracker->EnableGhostComparison(!imported && *enabled && !reference.empty() && wanted == reference &&
			paths.contains(reference) && paths.at(reference).stamp == referenceStamp &&
			(!selected.empty() || tracker->EligibleGhost(reference.runId)));
	}

	void GhostPlayback::OnFrame()
	{
		if (departing && tracker->PlaybackBinding() == departing) return;
		if (tracker->PlaybackBinding()) departing = 0;
		const auto timerMap = tracker->SpeedTimerBinding();
		const double now = Now();
		if (timerBinding != timerMap)
		{
			speedProbe = {};
			timerBinding = timerMap;
			timerRetryAt = 0;
		}
		if (!speedProbe.sequence && timerMap && !tracker->Running() && now >= timerRetryAt &&
			gameWrapper->IsInFreeplay() && !gameWrapper->GetLocalCar().IsNull())
		{
			timerRetryAt = now + 2.0;
			ArmSpeedTimer();
		}
		const auto current = gameWrapper->IsInFreeplay() ? tracker->PlaybackBinding() : 0;
		if (current != binding)
		{
			Stop();
			binding = current;
			waitForNextRun = false;
			// Underpass may bind twice while loading. Wait for the map to settle
			// before spawning a bot, without delaying the timer reader.
			resetUntil = std::max(resetUntil, now + 0.6);
			wasRunning = false;
			paths.clear();
			pb = {};
			Refresh();
			std::lock_guard lock(menuMutex);
			menu = {};
		}
		if (cleanupPending)
		{
			DrainCancelledSpawn();
			if (cleanupPending) return;
		}
		if (!binding) return;
		const bool off = !*enabled;
		const bool running = tracker->Running();
		if (wasRunning && !running)
		{
			// The writer signals publication, including during a new run.
			gap.reset();
		}
		// Speed Rings can restart level one without an intervening idle frame.
		if (waitForNextRun && (!running || runGeneration != tracker->RunGeneration()))
		{
			if (worldGhost.empty()) Refresh();
			tracker->ClearRacedGhost();
			retiredId = {};
			waitForNextRun = false;
		}
		runGeneration = tracker->RunGeneration();
		if (!wasRunning && running) nextGap = 0;
		wasRunning = running;
		Catalogue(off, now);
		if (waiting)
		{
			if (off) Stop();
			else FindSpawnedCar();
			return;
		}
		const auto& selected = selections[tracker->PlaybackMap()];
		const auto& wanted = selected.empty() ? pb : selected;
		if (!off && loaded.empty() && (scan.valid() || std::isfinite(refreshAt))) return;
		if (!retiredId.empty() && (wanted != retiredId || !paths.contains(wanted) || paths.at(wanted).stamp != referenceStamp))
		{
			// A lost actor still waits for the next run, as it has no retired ID.
			tracker->ClearRacedGhost();
			retiredId = {};
			waitForNextRun = false;
		}
		if (!off && replay.pending)
		{
			if (!SameRecording(wanted))
			{
				// A changed PB, replacement file or new selection still needs travel.
				replay = {};
				tracker->ClearRacedGhost();
				retiredId = {};
			}
			else
			{
				if (!replay.returned || now < replay.settleUntil || now < retryAt) return;
				auto local = gameWrapper->GetLocalCar();
				if (!replay.Observe(now, local.memory_address, OldGhostGone()))
				{
					if (now > replay.settleUntil + 3 && !replay.localCar)
					{
						replay = {};
						Status("Cannot verify ghost cleanup. Reload the map.");
					}
					return;
				}
				Load(wanted);
				return;
			}
		}
		if (off)
		{
			retryAt = 0;
			if (!suspended)
			{
				suspended = true;
				Status("Ghost off");
				if (ghostAddress)
					LOG("Rings ++: hiding ghost {} without removing the bot.", loaded.runId);
			}
		}
		else
		{
			const bool resumed = suspended;
			if (resumed)
			{
				suspended = false;
				if (!retiredId.empty())
					Status("Recording finished. Reset training to race again.");
				if (ghostAddress && wanted == loaded)
				{
					Status(player + "  " + duration);
					LOG("Rings ++: resuming ghost {} on the same bot at {:.3f} s.", loaded.runId, tracker->RunTimeNow());
				}
			}
			if (!paths.contains(wanted))
			{
				if (missingReported && !resumed && loaded.empty()) return;
				missingReported = true;
				queued = false;
				if (!loaded.empty()) Stop();
				retryAt = 0;
				Status(selected.empty() ? "No eligible PB recorded. Select a saved run." :
					"Recording missing. Choose another run.");
				return;
			}
			missingReported = false;
			// Keep the current bot hidden and collision-disabled until map travel.
			// Never force a reload here: the player may be in a timed run.
			if (!worldGhost.empty() && (wanted != worldGhost || loaded.empty()))
			{
				if (!queued || resumed)
				{
					queued = true;
					Status("Ghost queued. Reload the map to race it.");
					LOG("Rings ++: queued {} for map reload, keeping the current bot.", wanted.runId);
				}
			}
			else
			{
				if (queued)
				{
					queued = false;
					if (wanted == loaded) Status(player + "  " + duration);
				}
				if (waitForNextRun) return;
				if (wanted != loaded && now >= resetUntil && now >= retryAt && !gameWrapper->GetLocalCar().IsNull())
					Load(wanted);
			}
		}
		if (waiting || loaded.empty()) return;
		auto car = Ghost();
		const auto localAddress = gameWrapper->GetLocalCar().memory_address;
		if (car.IsNull())
		{
			// Water can demolish both cars. Keep comparison times while
			// waiting for a different local car in this exact attempt.
			if (running && !off && lastLocalCar && localAddress != lastLocalCar &&
				ghostAddress && controller && playerEntry && loaded == wanted)
			{
				replay = { binding, ghostAddress };
				replay.AwaitReplacement(now, lastLocalCar, tracker->RunGeneration());
				if (SameRecording(wanted) && library::FileStamp(paths.at(wanted).path) == referenceStamp)
				{
					LOG("Rings ++: ghost detached during player respawn at {:.3f} s. Waiting for a replacement car.",
						tracker->RunTimeNow());
					QueueReplay(wanted);
					return;
				}
			}
			// Actor loss without evidence of player respawn can be travel.
			Stop();
			waitForNextRun = running;
			if (running)
			{
				LOG("Rings ++: lost ghost at {:.3f} s, waiting for map reload.", tracker->RunTimeNow());
				Status("Ghost unavailable. Reload the map.");
			}
			retryAt = now + 2;
			return;
		}
		if (localAddress) lastLocalCar = localAddress;
		if (collisionPass < 2 && now >= collisionAt)
		{
			CollisionOff(car);
			// A loadout rebuild can reset actor flags after a visibility change.
			if (hiddenNow) car.SetHidden2(1);
			++collisionPass;
			collisionAt = now + 1;
		}
		const double elapsed = running ? tracker->RunTimeNow() : 0.0;
		// An expired recording cannot resume in this run. Retire the bot while
		// its controller is still available, even if visibility was turned off.
		if (running && elapsed + playbackOffset > run.frames.back().time)
		{
			LOG("Rings ++: retiring ghost {} at {:.3f} s after final frame {:.3f} s.",
				loaded.runId, elapsed, run.frames.back().time);
			RetireRecording();
			return;
		}
		// Hidden or queued actors stay frozen. Continue collision repair and
		// retirement above, then sample the current pose only when racing.
		auto me = gameWrapper->GetLocalCar();
		if (off || me.IsNull() || wanted != loaded || !paths.contains(loaded) || paths.at(loaded).stamp != referenceStamp)
		{
			// Otherwise the guides freeze on the last displayed frame.
			guidesLive = false;
			SetVisible(car, false);
			return;
		}
		GhostFrame buffer;
		const auto* f = FrameAt(elapsed, buffer);
		if (!f)
		{
			guidesLive = false;
			SetVisible(car, false);
			return;
		}
		const Vector location{ f->location[0], f->location[1], f->location[2] };
		car.SetbFrozen(1);
		car.SetLocation(location);
		car.SetRotation(Rotator{ f->rotation[0], f->rotation[1], f->rotation[2] });
		car.SetVelocity(Vector{ 0, 0, 0 });
		// Use the existing loadout settling interval for bounded discovery.
		if (restoreAttempts && ScanFlatObjects() && now >= restoreAt)
		{
			flatCursor = flatLimit = 0;
			--restoreAttempts;
			restoreAt = now + 0.5;
			if (ApplyFlat())
			{
				restoreAttempts = 0;
				Status(player + "  " + duration);
				LOG("Rings ++: Flat ghost ready for {} at {:.3f} s with recorded body, Cristiano wheels and boost choice {}.",
					loaded.runId, elapsed, activeBoost);
			}
			else
				flat = {};
			if (!flat.instance && !restoreAttempts)
			{
				Stop();
				retryAt = std::numeric_limits<double>::infinity();
				Status("Could not apply Flat. Reload the map to retry.");
				return;
			}
		}

		if (elapsed < ghostTime)
		{
			gap.reset();
			nextGap = 0;
		}
		ghostTime = elapsed;
		displayedFrame = *f;
		guidesLive = true;
		boosting = running && (f->flags & GhostFlag::BoostActive);
		const auto pos = me.GetLocation();
		const float factor = ProximityFactor((pos - location).magnitude(), *fadeDistance);
		if (flat.instance && !SetFlatOpacity(GhostAlpha(*opacity) * factor, flat))
		{
			flat = {};
			restoreAttempts = 3;
			restoreAt = now + 0.5;
		}
		const bool hide = !flat.instance || factor <= 0;
		tagPosition = location;
		tagPosition.Z += 120.f;
		if (running && ShowTag() && !hide && now >= nextGap)
		{
			gap = PathGap(run, tracker->PlaybackLevel(), ghostTime + playbackOffset, pos.X, pos.Y, pos.Z);
			nextGap = now + 0.05;
		}
		SetVisible(car, !hide);
	}

	void GhostPlayback::LayoutTag(CanvasWrapper& canvas, float scale)
	{
		if (!tagParts.empty() && tagScale == scale && tagRomanized == *romanize)
			return;
		tagScale = scale;
		tagRomanized = *romanize;
		tagParts.clear();
		titleWidth = 0;
		const auto title = CanvasText(player, tagRomanized) + "  " + duration;
		titleHeight = canvas.GetStringSize(duration, scale, scale).Y;
		for (size_t start = 0; start < title.size();)
		{
			const auto end = title.find(kNameSquare, start);
			if (end != start)
			{
				auto text = title.substr(start, end - start);
				const float width = canvas.GetStringSize(text, scale, scale).X;
				tagParts.push_back({ std::move(text), width });
				titleWidth += width;
			}
			if (end == std::string::npos) break;
			const float advance = titleHeight * 0.75f;
			tagParts.push_back({ {}, advance });
			titleWidth += advance;
			start = end + 1;
		}
	}

	static void DrawGhostInputs(CanvasWrapper& canvas, const GhostFrame& frame,
		Vector2F origin = { 20, 0 }, float scale = 1, float font = 1.7f, float row = 24,
		float pad = 8, float track = 116, float column = 76, float slideWidth = 52)
	{
		const LinearColor bright(245, 248, 255, 255), dim(245, 248, 255, 150), active(95, 255, 165, 255);
		auto box = [&](float left, float top, float w, float h, LinearColor colour)
		{
			canvas.SetColor(colour);
			canvas.SetPosition(Vector2F{ origin.X + left, origin.Y + top });
			canvas.FillBox(Vector2F{ w, h });
		};
		auto label = [&](float left, float top, const char* text, LinearColor colour)
		{
			canvas.SetColor(colour);
			canvas.SetPosition(Vector2F{ origin.X + left, origin.Y + top });
			canvas.DrawString(text, font, font, true);
		};
		const float left = pad + column;
		const float centre = left + track / 2;
		label(pad, pad, "Ghost inputs", bright);
		const char* names[] = { "Throttle", "Steer", "Pitch", "Yaw", "Roll" };
		const float axes[] = { frame.throttle, frame.steer, frame.pitch, frame.yaw, frame.roll };
		for (int i = 0; i < 5; ++i)
		{
			const float top = pad + (i + 1) * row;
			label(pad, top, names[i], bright);
			const float mid = top + row / 2;
			box(left, mid - 3 * scale, track, 6 * scale, LinearColor(245, 248, 255, 65));
			const float value = std::clamp(axes[i], -1.f, 1.f) * (track / 2);
			if (value != 0) box(centre + std::min(0.f, value), mid - 3 * scale, std::abs(value), 6 * scale, active);
			box(centre - scale, mid - 5 * scale, 2 * scale, 10 * scale, bright);
		}
		const float buttons = pad + 6 * row;
		label(pad, buttons, "Jump", frame.flags & GhostFlag::Jump ? active : dim);
		label(left, buttons, "Boost", frame.flags & GhostFlag::BoostHeld ? active : dim);
		label(left + track - slideWidth, buttons, "Slide", frame.flags & GhostFlag::Handbrake ? active : dim);
	}

	void GhostPlayback::Draw(CanvasWrapper& canvas, const OverlayLayout& layout)
	{
		if (!binding || !*enabled || !gameWrapper->IsInFreeplay())
			return;
		// Hidden while the game is paused (pause menu), and from a finished run
		// (the results screen) until the next run starts or a reset.
		if (const auto finishes = tracker->FinishedRuns(); finishes != seenFinishes)
		{
			seenFinishes = finishes;
			afterFinish = true;
		}
		if (tracker->Running())
			afterFinish = false;
		if (afterFinish || gameWrapper->IsPaused()) return;
		if (!ghostAddress || suspended || !flat.instance) return;
		const bool racing = tracker->Running() && guidesLive;
		if (racing && *inputs)
		{
			// Keep the input panel next to the splits, even when moved to the bottom edge.
			const auto screen = canvas.GetSize();
			const float s = layout.scale;
			const float pad = OverlayLayout::padding * s, row = OverlayLayout::rowHeight * s;
			const float font = OverlayLayout::textScale * s;
			const float column = canvas.GetStringSize("Throttle", font, font).X + 14 * s;
			const float slideWidth = canvas.GetStringSize("Slide", font, font).X;
			const float track = std::max(156 * s, canvas.GetStringSize("Boost", font, font).X + 14 * s + slideWidth);
			const Vector2F box{ 2 * pad + column + track, 2 * pad + 7 * row };
			auto pos = layout.position;
			if (layout.extent.Y > 0)
			{
				const float below = pos.Y + layout.extent.Y + pad;
				if (below + box.Y <= screen.Y)
					pos.Y = below;
				else if (pos.Y >= box.Y + pad)
					pos.Y -= box.Y + pad;
				else
					pos.X += pos.X + layout.extent.X + pad + box.X <= screen.X
						? layout.extent.X + pad : -box.X - pad;
			}
			pos.X = std::clamp(pos.X, 0.f, std::max(0.f, screen.X - box.X));
			pos.Y = std::clamp(pos.Y, 0.f, std::max(0.f, screen.Y - box.Y));
			canvas.SetColor(OverlayLayout::Background());
			canvas.SetPosition(pos);
			canvas.FillBox(box);
			DrawGhostInputs(canvas, displayedFrame, pos, s, font, row, pad, track, column, slideWidth);
		}
		const bool drawTag = !hiddenNow && ShowTag();
		if (!drawTag && !(racing && (*pathLine || *markers))) return;
		auto camera = gameWrapper->GetCamera();
		if (camera.IsNull()) return;
		const auto r = camera.GetRotation();
		const auto origin = camera.GetLocation();
		const double yaw = r.Yaw * 3.14159265359 / 32768, pitch = r.Pitch * 3.14159265359 / 32768;
		const auto screen = canvas.GetSize();
		const double fx = std::cos(yaw) * std::cos(pitch), fy = std::sin(yaw) * std::cos(pitch), fz = std::sin(pitch);
		auto depth = [&](Vector point)
		{
			const auto d = point - origin;
			return d.X * fx + d.Y * fy + d.Z * fz;
		};
		auto at = [](const GhostFrame& frame) { return Vector{ frame.location[0], frame.location[1], frame.location[2] }; };
		auto project = [&](const GhostFrame& frame) -> std::optional<Vector2F>
		{
			const Vector point = at(frame);
			if (depth(point) < 10) return {};
			const auto pixel = canvas.ProjectF(point);
			if (pixel.X >= 0 && pixel.X < screen.X && pixel.Y >= 0 && pixel.Y < screen.Y)
				return pixel;
			return {};
		};
		const double time = ghostTime + playbackOffset;
		const float unit = std::clamp(screen.Y / 900.f, 1.f, 2.f);
		if (racing && *pathLine)
		{
			const auto colour = Colour();
			// Cut each piece at the near plane and the screen edges instead of
			// dropping it, so the line stays whole beside or behind the camera.
			auto previous = at(displayedFrame);
			UpcomingPath(run, deathFrames, time, [&](const GhostFrame& frame)
			{
				auto a = previous, b = at(frame);
				previous = b;
				constexpr double nearPlane = 10;
				const double da = depth(a), db = depth(b);
				if (da < nearPlane && db < nearPlane) return;
				if (da < nearPlane || db < nearPlane)
				{
					const float k = static_cast<float>((nearPlane - da) / (db - da));
					const Vector cut{ a.X + (b.X - a.X) * k, a.Y + (b.Y - a.Y) * k, a.Z + (b.Z - a.Z) * k };
					(da < nearPlane ? a : b) = cut;
				}
				auto pa = canvas.ProjectF(a), pb = canvas.ProjectF(b);
				if (!ClipSegment(pa.X, pa.Y, pb.X, pb.Y, static_cast<float>(screen.X), static_cast<float>(screen.Y)))
					return;
				const float alpha = static_cast<float>(120 - 60 * (frame.time - time));
				canvas.SetColor(LinearColor(255 * colour[0], 255 * colour[1], 255 * colour[2], alpha));
				canvas.DrawLine(pa, pb, 2 * unit);
			});
		}
		if (racing && *markers)
		{
			// Show the approach and leave the cross briefly after the respawn.
			auto it = std::lower_bound(deathFrames.begin(), deathFrames.end(), time - 3,
				[this](size_t i, double t) { return run.frames[i].time < t; });
			for (; it != deathFrames.end() && run.frames[*it].time <= time + 1.5; ++it)
			{
				const auto point = project(run.frames[*it]);
				if (!point) continue;
				const float x = point->X, y = point->Y, radius = 6 * unit;
				for (int pass = 0; pass < 2; ++pass)
				{
					canvas.SetColor(pass ? LinearColor(255, 116, 92, 245) : LinearColor(12, 18, 32, 200));
					for (float dy : { -radius, radius })
						canvas.DrawLine(Vector2F{ x - radius, y - dy }, Vector2F{ x + radius, y + dy }, (pass ? 2 : 4) * unit);
				}
			}
		}
		if (!drawTag || depth(tagPosition) <= 0)
			return;
		const auto p = canvas.Project(tagPosition);
		if (p.X < 0 || p.X >= screen.X || p.Y < 0 || p.Y >= screen.Y) return;
		const auto delta = gap ? std::format("  {:+.2f}s", *gap) : std::string{};
		const float scale = OverlayLayout::textScale * layout.scale;
		LayoutTag(canvas, scale);
		const float width = titleWidth + (delta.empty() ? 0.f : canvas.GetStringSize(delta, scale, scale).X);
		const float x = std::clamp(p.X - width / 2, 6.f, std::max(6.f, screen.X - width - 6.f));
		const float y = std::max(5.f, p.Y - titleHeight - 5.f);
		canvas.SetColor(OverlayLayout::Background());
		canvas.SetPosition(Vector2F{ x - 5, y - 4 });
		canvas.FillBox(Vector2F{ width + 10, titleHeight + 8 });
		canvas.SetColor(LinearColor(245, 248, 255, 255));
		float cursor = x;
		for (const auto& part : tagParts)
		{
			if (part.text.empty())
			{
				const float side = titleHeight * 0.55f;
				canvas.SetPosition(Vector2F{ cursor + (part.width - side) / 2, y + (titleHeight - side) / 2 });
				canvas.DrawBox(Vector2F{ side, side });
			}
			else
			{
				canvas.SetPosition(Vector2F{ cursor, y });
				canvas.DrawString(part.text, scale, scale, true);
			}
			cursor += part.width;
		}
		if (gap)
		{
			canvas.SetPosition(Vector2F{ x + titleWidth, y });
			canvas.SetColor(*gap > 0 ? LinearColor(255, 125, 110, 255) : LinearColor(95, 255, 165, 255));
			canvas.DrawString(delta, scale, scale, true);
		}
	}

	static std::uintptr_t PrivateWheelMaterial(std::uintptr_t base, std::uintptr_t wheel)
	{
		if (ue::PropertyOffset("ObjectProperty Engine.MeshComponent.CreateAndSetMaterialInstanceConstant.ReturnValue") != 8 ||
			ue::PropertyOffset("IntProperty Engine.MeshComponent.CreateAndSetMaterialInstanceConstant.ElementIndex") != 0)
			return 0;
		const int parentOffset = ue::PropertyOffset("ObjectProperty Engine.MaterialInstance.Parent");
		if (parentOffset < 0)
			return 0;
		struct { int index, pad; std::uintptr_t material; } slot{ 0, 0, base };
		if (!ue::Call(wheel, "Function Engine.MeshComponent.SetMaterial", &slot))
			return 0;
		struct { int index, pad; std::uintptr_t result, local; } create{};
		if (!ue::Call(wheel, "Function Engine.MeshComponent.CreateAndSetMaterialInstanceConstant", &create))
			return 0;
		const auto instance = create.result;
		std::uintptr_t parent = 0;
		if (!instance || ue::Outer(instance) != wheel || ue::ClassName(instance) != "MaterialInstanceConstant" ||
			!ue::ReadMemory(instance + parentOffset, &parent, sizeof(parent)) || parent != base)
			return 0;
		return instance;
	}
	bool GhostPlayback::SetFlatOpacity(float opacity, FlatState& state)
	{
		const auto rgbNow = Colour();
		if (opacity == state.applied && state.colour == rgbNow)
			return true;
		// Resolve the live wheel again. A respawn can invalidate the entire loadout.
		if (!ue::Ready() || state.wheelIndex < 0 || state.wheelIndex >= ue::ObjectCount())
			return false;
		const auto wheel = ue::ObjectAt(state.wheelIndex);
		std::uintptr_t owner = 0;
		struct { int index, pad; std::uintptr_t material; } slot{};
		if (!wheel || ue::ClassName(wheel) != "StaticMeshComponent_TA" ||
			!ue::ReadMemory(wheel + state.ownerOffset, &owner, sizeof(owner)) || owner != ghostAddress ||
			!ue::Call(wheel, "Function Engine.MeshComponent.GetMaterial", &slot) ||
			slot.material != state.instance || ue::Outer(slot.material) != wheel)
			return false;
		struct { int index, number; float value[4]; std::uint32_t ok; } param{
			state.parameter, 0, { rgbNow[0], rgbNow[1], rgbNow[2], opacity }, 0 };
		if (!ue::Call(slot.material, "Function Engine.MaterialInstanceConstant.SetVectorParameterValue", &param))
			return false;
		state.colour = rgbNow;
		state.applied = opacity;
		return true;
	}
	std::array<float, 3> GhostPlayback::Colour() const
	{
		const auto c = *rgb;
		return { ((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f };
	}

	bool GhostPlayback::ScanFlatObjects()
	{
		if (!ue::Ready()) return true;
		if (!flatLimit)
		{
			flatLimit = ue::ObjectCount();
			flatCandidates.clear();
		}
		if (flatCursor >= flatLimit) return true;
		static const std::unordered_set<std::string> targets = {
			"Material EngineDebugMaterials.TerrainCollisionMaterial",
			"StaticMesh Wheel_SoccerBall.Rim_SB_SM",
			"ObjectProperty Engine.ActorComponent.Owner",
			"ObjectProperty Engine.StaticMeshComponent.StaticMesh",
			"ObjectProperty Engine.MeshComponent.CreateAndSetMaterialInstanceConstant.ReturnValue",
			"IntProperty Engine.MeshComponent.CreateAndSetMaterialInstanceConstant.ElementIndex",
			"ObjectProperty Engine.MaterialInstance.Parent",
			"Function Engine.MeshComponent.GetMaterial",
			"Function Engine.MeshComponent.SetMaterial",
			"Function Engine.MeshComponent.GetNumElements",
			"Function Engine.MeshComponent.CreateAndSetMaterialInstanceConstant",
			"Function Engine.MaterialInstanceConstant.GetVectorParameterValue",
			"Function Engine.MaterialInstanceConstant.SetVectorParameterValue",
			"Function Engine.PrimitiveComponent.SetHidden"
		};
		static const auto leaves = [] {
			std::unordered_set<std::string> names;
			for (const auto& path : targets) names.insert(path.substr(path.rfind('.') + 1));
			return names;
		}();
		const double until = Now() + 0.0015;
		const int count = std::min(flatLimit, ue::ObjectCount());
		while (flatCursor < count)
		{
			const int i = flatCursor++;
			const auto object = ue::ObjectAt(i);
			if (object)
			{
				if (leaves.contains(ue::Name(object)))
				{
					const auto path = ue::FullName(object);
					if (targets.contains(path)) ue::RememberObject(i, path);
				}
				const auto cls = ue::ClassName(object);
				if (cls == "CarMeshComponent_TA" || cls == "StaticMeshComponent_TA" ||
					cls == "SkeletalMeshComponent_TA" || cls.find("Nameplate") != std::string::npos)
					flatCandidates.push_back(i);
			}
			if (flatCursor % 256 == 0 && Now() >= until) break;
		}
		return flatCursor >= count;
	}

	bool GhostPlayback::ApplyFlat()
	{
		auto ghost = Ghost();
		auto me = gameWrapper->GetLocalCar();
		if (!ue::Ready() || ghost.IsNull() || me.IsNull() || ghostAddress == me.memory_address)
			return false;
		const auto base = ue::FindObject("Material EngineDebugMaterials.TerrainCollisionMaterial");
		const int parameter = ue::FindName("CollisionColor");
		if (!base || parameter <= 0) return false;
		std::vector<std::uintptr_t> bodies, plates;
		const int owner = ue::PropertyOffset("ObjectProperty Engine.ActorComponent.Owner");
		const int mesh = ue::PropertyOffset("ObjectProperty Engine.StaticMeshComponent.StaticMesh");
		const auto rim = ue::FindObject("StaticMesh Wheel_SoccerBall.Rim_SB_SM");
		if (owner < 0 || mesh < 0 || !rim) return false;
		// The player can have the same wheel asset. Only edit individual components
		// owned directly by the live ghost. Do not cache these across loadouts.
		auto matches = [&](std::uintptr_t o) {
			std::uintptr_t car = 0, asset = 0;
			return o && ue::ClassName(o) == "StaticMeshComponent_TA" &&
				ue::ReadMemory(o + owner, &car, sizeof(car)) && car == ghostAddress &&
				ue::ReadMemory(o + mesh, &asset, sizeof(asset)) && asset == rim;
		};
		std::vector<std::uintptr_t> wheels;
		std::vector<std::uintptr_t> accessories;
		int firstWheel = -1;
		const int count = ue::ObjectCount();
		// Slots may have been recycled during the scan. Recheck every class,
		// outer, owner and asset on the live object before touching materials.
		for (int i : flatCandidates)
		{
			if (i >= count) continue;
			const auto o = ue::ObjectAt(i);
			const auto directOuter = ue::Outer(o);
			if (directOuter)
			{
				auto outer = directOuter;
				for (int depth = 0; outer && depth < 3; ++depth, outer = ue::Outer(outer))
					if (outer == ghostAddress)
					{
						const auto cls = ue::ClassName(o);
						if (cls == "CarMeshComponent_TA") bodies.push_back(o);
						if (cls.find("Nameplate") != std::string::npos && cls.find("MeshComponent") != std::string::npos)
							plates.push_back(o);
						break;
					}
			}
			// A spawned bot can retain a topper or flag even with a body-only preset.
			// Inspect separate meshes only, never hide a car body or shared asset.
			if (o && directOuter == ghostAddress)
			{
				const auto cls = ue::ClassName(o);
				if (cls == "StaticMeshComponent_TA" || cls == "SkeletalMeshComponent_TA")
				{
					struct { int index, pad; std::uintptr_t material; } slot{};
					std::uintptr_t asset = 0;
					if (cls == "StaticMeshComponent_TA")
						ue::ReadMemory(o + mesh, &asset, sizeof(asset));
					const auto model = asset ? Lower(ue::FullName(asset)) : std::string{};
					const auto name = ue::Call(o, "Function Engine.MeshComponent.GetMaterial", &slot) && slot.material
						? Lower(ue::FullName(slot.material)) : std::string{};
					if (model.starts_with("staticmesh hat_") || name.find(" hat_") != std::string::npos ||
						name.find("countryflag_") != std::string::npos ||
						name.find("flag.mat_vertexflag") != std::string::npos ||
						model.starts_with("staticmesh antenna_") || model.starts_with("staticmesh countryflag_") ||
						name.find(" antenna_") != std::string::npos)
					{
						LOG("Rings ++: accessory mesh {} material {}.", model, name);
						accessories.push_back(o);
					}
				}
			}
			if (!matches(o))
				continue;
			struct { std::int32_t value; } num{};
			if (ue::Call(o, "Function Engine.MeshComponent.GetNumElements", &num) && num.value == 2)
			{
				if (wheels.empty())
					firstWheel = i;
				wheels.push_back(o);
			}
		}
		if (wheels.size() != 4)
		{
			LOG("Rings ++: found {} two-slot Cristiano wheels on the ghost, expected four. No changes.", wheels.size());
			return false;
		}
		const auto material = PrivateWheelMaterial(base, wheels.front());
		if (!material || bodies.empty()) return false;
		FlatState candidate = { -1.f, firstWheel, owner, parameter, material };
		if (!SetFlatOpacity(GhostAlpha(*opacity), candidate)) return false;
		struct { int index, number; float value[4]; std::uint32_t ok; } read{ parameter, 0, {}, 0 };
		if (!ue::Call(material, "Function Engine.MaterialInstanceConstant.GetVectorParameterValue", &read) || !read.ok)
			return false;
		for (int i = 0; i < 4; ++i)
			if (!std::isfinite(read.value[i]) || std::abs(read.value[i] - (i == 3 ? candidate.applied : candidate.colour[i])) > 0.0001f)
				return false;

		auto setSlot = [&](std::uintptr_t component, int index) {
			struct { int index, pad; std::uintptr_t value; } slot{ index, 0, material };
			if (!ue::Call(component, "Function Engine.MeshComponent.SetMaterial", &slot)) return false;
			slot.value = 0;
			return ue::Call(component, "Function Engine.MeshComponent.GetMaterial", &slot) && slot.value == material;
		};
		for (auto body : bodies)
		{
			struct { std::int32_t value; } num{};
			if (!ue::Call(body, "Function Engine.MeshComponent.GetNumElements", &num) || num.value <= 0 || num.value > 32)
				return false;
			for (int i = 0; i < num.value; ++i)
				if (!setSlot(body, i)) return false;
		}
		for (auto wheel : wheels)
			if (!matches(wheel) || !setSlot(wheel, 0) || !setSlot(wheel, 1)) return false;
		for (auto part : accessories)
			if (ue::Outer(part) == ghostAddress) plates.push_back(part);
		for (auto part : plates)
		{
			struct { std::uint32_t value; } hide{ 1 };
			ue::Call(part, "Function Engine.PrimitiveComponent.SetHidden", &hide);
		}
		if (Ghost().IsNull()) return false;
		flat = candidate;
		return true;
	}
}
