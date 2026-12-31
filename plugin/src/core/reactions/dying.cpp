// Deaths: the killing blow, dying on her feet in Delirium, the corpse going limp.
//
// What Skyrim does with a kill (KillImpl, read in IDA): AI off, death events, then either the ragdoll at once
// ("instant ragdoll") or first a canned death animation if her behaviour graph has one for the moment; once a ragdoll
// it is pushed by the killing hit (stored on her process), else carries her movement, else gets a nudge forward.
//
// The killing blow kills now, with the instant ragdoll (no canned animation can fight the pose). Delirium has her on
// her feet and plays the stumble; Skyrim's ragdoll is pinned to Delirium's pose (the lead drive, body/drive.cpp, kept
// on: each step every body gets the velocity that lands it on Delirium's pose) until she is down, then she dies in
// Delirium as she lies. How long that takes is the death's own: no timer, only StepPinned's guard for a corpse stuck
// standing.
#include "shared.h"

namespace delirium
{
	namespace
	{
		constexpr std::array<int, 6> kUpperParts{ 8, 9, 10, 11, 13, 17 };  // spine1-3, neck, clavicles: where a killing blow lands
		constexpr float              kHeldHealth = 150.0f;  // the killing blow on her feet: the shot task's "stays up, fights it" health
		// dead on her feet but not going down: the balancer holds a corpse up. Upright and this slow for this long, or
		// pinned this long at all (a guard, never a death's length), she is let go
		constexpr float kStuckSpeed = 0.15f;  // m/s, her centre of mass
		constexpr float kStuckTime = 2.0f;    // s
		constexpr float kPinMax = 20.0f;      // s

		// who is dead on her feet: read by Eligible and the hit code outside lock_
		std::mutex              g_pinLock;
		std::vector<RE::FormID> g_pinned;
		std::atomic<int>        g_pinnedCount{ 0 };

		void SetPinned(RE::FormID a_id, bool a_on)
		{
			std::scoped_lock l(g_pinLock);
			std::erase(g_pinned, a_id);
			if (a_on) {
				g_pinned.push_back(a_id);
			}
			g_pinnedCount = static_cast<int>(g_pinned.size());
		}

		// the kill we make ourselves comes back through the kill hook on the same thread: let through. Per thread,
		// Skyrim deals blows from its job threads too, several at once
		thread_local const RE::Actor* t_ourKill = nullptr;

		void Kill(RE::Actor* a_actor, RE::Actor* a_attacker, float a_damage, bool a_sendEvent, bool a_ragdollInstant)
		{
			t_ourKill = a_actor;
			a_actor->KillImpl(a_attacker, a_damage, a_sendEvent, a_ragdollInstant);
			t_ourKill = nullptr;
		}

		void GoLimp(NmAgent* a_agent, NmWorld* a_world, const char* a_mask = nullptr)
		{
			if (!a_mask) {
				dl.nm_msg_begin(a_agent, "stopAllBehaviours");
				dl.nm_msg_send(a_agent, a_world);
			}
			dl.nm_msg_begin(a_agent, "bodyRelax");
			dl.nm_msg_set_bool(a_agent, "start", 1);
			if (a_mask) {
				dl.nm_msg_set_string(a_agent, "mask", a_mask);
			}
			dl.nm_msg_set_float(a_agent, "relaxation", 100.0f);
			dl.nm_msg_set_float(a_agent, "damping", 1.0f);
			dl.nm_msg_set_bool(a_agent, "holdPose", 0);
			dl.nm_msg_send(a_agent, a_world);
		}

		struct KillingHit
		{
			int         part{};
			float       hp[3]{};
			bool        havePoint{};
			bool        melee{};
			float       strikePush{};
			V3          dir{};
			bool        haveDir{};
			const char* source{ "random upper" };
		};

		template <class NearestFn>
		KillingHit ResolveKillingHit(NmAgent* a_agent, const RE::NiPoint3& a_origin, RE::Actor* a_actor, float a_maxAge, NearestFn&& a_nearest)
		{
			KillingHit out;
			out.part = kUpperParts[std::uniform_int_distribution<int>(0, 5)(Rng())];
			if (a_actor) {
				LastHit last;
				if (RecentHit(a_actor->GetFormID(), a_maxAge, last)) {
					if (last.exact) {
						const RE::NiPoint3 h = (last.at - a_origin) * kUnit;
						out.hp[0] = h.x;
						out.hp[1] = h.y;
						out.hp[2] = h.z;
						out.part = a_nearest(out.hp);
						out.havePoint = true;
						out.source = "where the blow landed";
					}
					if (last.strike > 0.0f) {
						out.dir = { last.strikeDir.x, last.strikeDir.y, last.strikeDir.z };
						out.strikePush = last.strike;
						out.haveDir = true;
						out.melee = true;
					} else if (last.dir.Length() > 1e-3f) {
						out.dir = { last.dir.x, last.dir.y, last.dir.z };
						out.haveDir = true;
					}
				}
				RE::NiPoint3 at, vel;
				if (!out.havePoint && RecentImpact(a_actor, a_maxAge, at, vel) && vel.Length() > 1.0f) {
					const RE::NiPoint3 h = (at - a_origin) * kUnit;
					out.hp[0] = h.x;
					out.hp[1] = h.y;
					out.hp[2] = h.z;
					out.part = a_nearest(out.hp);
					out.havePoint = true;
					out.source = "where it went in";
					if (!out.melee) {
						out.dir = { vel.x, vel.y, vel.z };
						out.haveDir = true;
					}
				}
			}
			if (!out.havePoint) {
				float hq[4]{};
				dl.nm_agent_get_part_transform(a_agent, out.part, out.hp, hq);
			}
			return out;
		}
	}

	bool DeadOnFeet(const RE::Actor* a_actor)
	{
		if (!a_actor || g_pinnedCount.load(std::memory_order_relaxed) == 0) {
			return false;
		}
		std::scoped_lock l(g_pinLock);
		return std::ranges::find(g_pinned, a_actor->GetFormID()) != g_pinned.end();
	}

	std::uint32_t Engine::ScanSevered(const Active& a, RE::Actor* a_actor) const
	{
		std::uint32_t mask = 0;
		if (a_actor && a_actor->IsLimbGone(RE::BGSBodyPartDefs::LIMB_ENUM::kHead)) {
			mask |= kHeadSeverMask;
		}
		const float worldFloor = 0.05f * std::max(a.scale, 0.25f);
		for (std::size_t i = 0; i < 21; ++i) {
			const auto* n = a.ref[i];
			if (n && (n->local.scale < 0.05f || n->world.scale < worldFloor)) {
				mask |= (1u << i);
			}
		}
		// propagate down the part hierarchy (kParent[i] < i for every i > 0)
		for (std::size_t i = 1; i < 21; ++i) {
			if (kParent[i] >= 0 && (mask & (1u << static_cast<std::size_t>(kParent[i])))) {
				mask |= (1u << i);
			}
		}
		return mask;
	}

	void Engine::HandleDismemberment(Active& a, RE::Actor* a_actor)
	{
		const std::uint32_t prev = a.severed;
		const std::uint32_t cur = ScanSevered(a, a_actor);
		a.severed = cur;
		const bool fatal = (cur & kFatalSeverMask) != 0;
		if (cur != prev) {
			logger::info("{:08X}: dismembered (parts 0x{:06X}{})", a_actor->GetFormID(), cur, fatal ? ", fatal" : "");
		}
		if (!a.death) {
			return;
		}
		if (fatal && (a.IsPinned() || a.airDeath || (cur & kFatalSeverMask) != (prev & kFatalSeverMask))) {
			a.collapseAt = -1.0f;
			a.airDeath = false;
			if (a.IsPinned()) {
				Unpin(a, "dismembered");
			}
			StopEnv(a, true);
			a.ground.Stop();
			a.ground.dying = true;
			a.ground.ended = true;
			GoLimp(a.agent, a.world);
			return;
		}
		if ((cur & kLeftArmMask) && !(prev & kLeftArmMask)) {
			GoLimp(a.agent, a.world, "la");
		}
		if ((cur & kRightArmMask) && !(prev & kRightArmMask)) {
			GoLimp(a.agent, a.world, "ra");
		}
	}

	bool Engine::OnKill(RE::Actor* a_actor, RE::Actor* a_attacker, float a_damage, bool a_sendEvent, bool)
	{
		if (!a_actor || a_actor == t_ourKill || !ready_ || Excluded(a_actor)) {
			return false;
		}
		return DieOnFeet(a_actor, a_attacker, a_damage, a_sendEvent);  // kills outside lock_
	}

	bool Engine::DieOnFeet(RE::Actor* a_actor, RE::Actor* a_attacker, float a_damage, bool a_sendEvent)
	{
		// on the thread the blow came on (Skyrim's main thread or one of its job threads), where Skyrim's own kill
		// would have run
		const auto id = a_actor->GetFormID();
		bool       pin = true;
		{
			std::scoped_lock                       l(lock_);
			std::unique_lock<std::recursive_mutex> al;
			auto                                   act = FindActive(a_actor);
			if (act) {
				al = std::unique_lock(act->mtx);
				if (act->released) {
					act.reset();
					al.unlock();
				}
			}
			if (act) {
				// down, thrown, dying or fatally dismembered already: she dies as it plays, without pinning upright
				act->severed = ScanSevered(*act, a_actor);
				pin = act->phase == Active::Phase::Upright && !act->death && !(act->severed & kFatalSeverMask);
			} else {
				// people on their feet only: one already in a ragdoll, killmove or decapitated dies at once
				if (!Eligible(a_actor, "killing blow", false)) {
					return false;
				}
				if (a_actor->IsInRagdollState() || a_actor->IsInKillMove() || a_actor->IsLimbGone(RE::BGSBodyPartDefs::LIMB_ENUM::kHead)) {
					logger::info("{:08X}: killing blow in a ragdoll, killmove or decapitated: dies at once", id);
					return false;
				}
				act = Activate(a_actor, al, false);
				if (!act) {
					logger::info("{:08X}: killing blow: Delirium can't take her, Skyrim's own death", id);
					return false;
				}
				act->severed = ScanSevered(*act, a_actor);
				if (act->severed & kFatalSeverMask) {
					pin = false;
				}
			}
			if (pin) {
				act->EnterPinnedDeath(id);
				SetPinned(id, true);
			}
			logger::info("{:08X}: killing blow ({:.0f} damage, by {:08X}): dies now{}", id, a_damage, a_attacker ? a_attacker->GetFormID() : 0,
				pin ? ", on her feet in Delirium (Skyrim's ragdoll pinned to her until she is down)" : ", as she is");
		}
		Kill(a_actor, a_attacker, a_damage, a_sendEvent, true);  // instant ragdoll: no canned death animation
		if (!a_actor->IsDead()) {
			logger::info("{:08X}: still alive after the kill? (essential, a script)", id);
			if (auto act = FindActive(a_actor)) {
				std::scoped_lock al(act->mtx);
				if (!act->released) {
					Unpin(*act, "not dead");
				}
			}
			return true;
		}
		if (pin) {
			// the blow's own reaction comes after the kill (React, as dying); none (a burn, a fall, the console): a shot
			g_tasks->AddTask([h = a_actor->GetHandle(), k = a_attacker ? a_attacker->GetHandle() : RE::ActorHandle{}]() {
				if (auto t = h.get()) {
					auto killer = k.get();
					Engine::Get().StumbleShot(t.get(), killer.get());
				}
			});
		}
		return true;
	}

	void Engine::StumbleShot(RE::Actor* a_actor, RE::Actor* a_killer)
	{
		if (auto act = FindActive(a_actor)) {
			std::scoped_lock al(act->mtx);
			if (!act->released && act->IsPinned() && !act->heldDeath) {
				act->severed = ScanSevered(*act, a_actor);
				if (act->severed & kFatalSeverMask) {
					act->death = true;
					act->collapseAt = -1.0f;
					Unpin(*act, "dismembered");
					StopEnv(*act, true);
					act->ground.Stop();
					act->ground.dying = true;
					act->ground.ended = true;
					GoLimp(act->agent, act->world);
					return;
				}
				act->heldDeath = true;
				StartShot(*act, a_actor, a_killer);
			}
		}
	}

	void Engine::StartShot(Active& a, RE::Actor* a_actor, RE::Actor* a_killer)
	{
		float cp[3]{}, cq[4]{};
		dl.nm_agent_get_part_transform(a.agent, kChest, cp, cq);
		V3 dir{};
		if (a_killer) {
			const RE::NiPoint3 kp = (a_killer->GetPosition() - a.origin) * kUnit;
			dir = { cp[0] - kp.x, cp[1] - kp.y, 0.0f };
		}
		if (dir.x * dir.x + dir.y * dir.y < 1e-4f) {
			const float h = a_actor->GetAngleZ();
			dir = { -std::sin(h), -std::cos(h), 0.0f };  // from the front
		}
		const KillingHit hit = ResolveKillingHit(a.agent, a.origin, a_actor, 0.5f, [&](const float* p) { return NearestPart(a, p); });
		if (hit.haveDir) {
			dir = hit.dir;
		}
		const float ln = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
		const float d[3]{ ln > 1e-4f ? dir.x / ln : 0.0f, ln > 1e-4f ? dir.y / ln : 1.0f, ln > 1e-4f ? dir.z / ln : 0.0f };
		const float hd = a_actor->GetAngleZ();
		const bool  fromBehind = (d[0] * std::sin(hd) + d[1] * std::cos(hd)) > 0.45f;
		NoteHurt(a, hit.part, hit.hp);
		PickDeathStyle(a, hit.part, fromBehind);
		std::string key;
		auto        row = StyleRow(a, key);
		if (!row) {
			row = FindRule({ "stand.lethal" }, key);
		}
		const bool collapse = !row || row->Has("collapse");
		if (dl.nm_agent_task_shot(a.agent, a.world, hit.melee ? "MELEE" : nullptr, hit.part, hit.hp, d, row ? row->Value("shot", kHeldHealth) : kHeldHealth) < 0) {
			logger::error("  shot task: {}", LastError());
		} else {
			a.burnUntil = a.shockUntil = a.chillUntil = -1.0f;
			if (hit.strikePush > 0.0f) {
				const float want = (row ? row->Value("push", 1.0f) : 1.0f) * std::min(hit.strikePush, meleeMaxPush_);
				AddPush(a, hit.hp, { d[0], d[1], d[2] }, want, pelvisShare_);
			}
			a.collapseAt = collapse ? a.age + Rand(collapseMin_, collapseMax_) : -1.0f;
			logger::info("{:08X}: dying on her feet: shot task on {} ({}) [{}], collapsing in {:.1f} s", a_actor->GetFormID(),
				rig_[static_cast<std::size_t>(hit.part)].name, hit.havePoint ? "exact hit" : "random upper", key, a.collapseAt - a.age);
			StartDeathStyle(a, a_actor, { d[0], d[1], 0.0f });
		}
	}

	void Engine::Unpin(Active& a, const char* a_why)
	{
		if (!a.IsPinned()) {
			return;
		}
		a.ExitPinnedDeath();
		SetPinned(a.pinId, false);
		logger::info("{:08X}: dead on her feet no more ({}), {:.1f} s pinned: Delirium follows Skyrim's ragdoll", a.pinId, a_why,
			a.age - a.pinAt);
	}

	void Engine::StepPinned(Active& a, bool a_down, float a_dt)
	{
		float cp[3]{}, cv[3]{};
		dl.nm_agent_get_com(a.agent, cp, cv);
		// her death style first: kneeling or crawling she stays pinned whatever the down check says, until it is over
		const StyleStep style = StepDeathStyle(a, a_down);
		const bool      holds = style == StyleStep::Holds;
		// still while no collapse is pending: the collapse to come is what drops her, a stand before it is the shot's
		const bool still = !holds && a.collapseAt < 0.0f && std::sqrt(cv[0] * cv[0] + cv[1] * cv[1] + cv[2] * cv[2]) < kStuckSpeed;
		a.pinStill = still ? a.pinStill + a_dt : 0.0f;
		const char* why = style == StyleStep::Down     ? "her death style is over" :
		                  a_down && !holds             ? "she is down" :
		                  a.pinStill >= kStuckTime     ? "stuck standing" :
		                  a.age - a.pinAt >= kPinMax   ? "pinned too long" :
		                                                 nullptr;
		if (!why) {
			return;
		}
		Unpin(a, why);
		if (a.death) {
			StartDying(a, { cv[0], cv[1], 0.0f }, true);
		}
	}

	void Engine::StartDying(Active& a, const V3& a_moving, bool a_held)
	{
		if (auto self = a.actor.get()) {
			a.severed = ScanSevered(a, self.get());
		}
		if (a.severed & kFatalSeverMask) {
			StopEnv(a, true);
			a.ground.Stop();
			a.ground.dying = true;
			a.ground.ended = true;
			GoLimp(a.agent, a.world);
			logger::info("  dying: dismembered (parts 0x{:06X}), straight limp", a.severed);
			return;
		}
		// the reaction table: die.held(.element) after dying on her feet, else die.element, die.type, die (her last blow);
		// by default from [Deaths]
		const std::string el = ElementName(a.lastElement);
		std::vector<std::string> keys;
		if (a_held) {
			if (!el.empty()) {
				keys.push_back("die.held." + el);
			}
			keys.push_back("die.held");
		} else {
			if (!el.empty()) {
				keys.push_back("die." + el);
			}
			if (a.lastType >= 0) {
				keys.push_back(std::string("die.") + TypeName(a.lastType));
			}
			keys.push_back("die");
		}
		std::string key = "([Deaths])";
		Rule        rule;
		if (auto found = FindRule(keys, key)) {
			rule = std::move(*found);
		} else {
			rule = ParseRule(a_held ? fmt::format("writhe:{}", dyingWrithe_) :
			                          fmt::format("shot:{}, push, catch:{}, writhe:{}", dyingHealth_, dyingCatch_, dyingWrithe_));
		}
		const auto chance = [&](std::string_view n) { return rule.Has(n) ? rule.Value(n, 1.0f) : 0.0f; };
		logger::info("  dying row [{}: {}]", key, rule.text);
		// her killer: she looks at them on the ground
		if (auto self = a.actor.get()) {
			if (auto killer = self->GetActorRuntimeData().myKiller; killer) {
				a.by = killer;
			}
		}
		if (a_held) {
			// stop any standing-death style / environment behaviours so their forces never leak into Skyrim's ragdoll
			StopEnv(a, true);
			for (const char* m : { "kneel", "learnedCrawl", "staggerFall", "smartFall", "leanInDirection", "headLook" }) {
				dl.nm_msg_begin(a.agent, m);
				dl.nm_msg_set_bool(a.agent, "start", 0);
				dl.nm_msg_send(a.agent, a.world);
			}
			// she already took the blow on her feet: no new shot or push, her reaction runs on into the fall, then limp.
			// After Knees or Crawl she is already on the ground (and balance was stopped, so has_fallen may be false): start promptly
			const bool        alreadyDown = a.feet.started && (a.feet.style == DeathStyle::Knees || a.feet.style == DeathStyle::Crawl);
			const float       limpAt = a.age + (alreadyDown ? 0.15f : Rand(0.8f, 1.6f));
			const std::string plan = PlanDying(a, rule, a.age, limpAt);
			logger::info("  dying plan (after dying on her feet): {}limp after {:.1f} s at the latest", plan, a.ground.startAt - a.age);
			return;
		}
		// the killing blow as a shot at no health: Delirium's own hit reaction (stagger, clutch, collapse). From the
		// killer to the chest, else along the way the body already moves, else from the front
		float cp[3]{}, cq[4]{};
		dl.nm_agent_get_part_transform(a.agent, kChest, cp, cq);
		V3          dir = a_moving;
		std::string from = "its own motion";
		if (auto self = a.actor.get()) {
			if (auto killer = self->GetActorRuntimeData().myKiller.get()) {
				const RE::NiPoint3 k = (killer->GetPosition() - a.origin) * kUnit;
				dir = { cp[0] - k.x, cp[1] - k.y, 0.0f };
				from = "the killer";
			}
		}
		if (dir.x * dir.x + dir.y * dir.y < 1e-4f) {
			dir = { 0.0f, 0.0f, 0.0f };
			from = "nowhere (no motion, no killer)";
		} else {
			// up to 25 deg either way, so every corpse doesn't fall the same way
			const float t = Rand(-0.44f, 0.44f), cs = std::cos(t), sn = std::sin(t);
			dir = { dir.x * cs - dir.y * sn, dir.x * sn + dir.y * cs, 0.0f };
			const float l = std::sqrt(dir.x * dir.x + dir.y * dir.y);
			dir = { dir.x / l, dir.y / l, 0.0f };
		}
		// hit somewhere on the upper body unless her last weapon hit or projectile impact gave the exact point
		auto             self = a.actor.get();
		const KillingHit hit = ResolveKillingHit(a.agent, a.origin, self.get(), 1.5f, [&](const float* p) { return NearestPart(a, p); });
		if (hit.havePoint) {
			from = fmt::format("{}, {}", from, hit.source);
		}
		NoteHurt(a, hit.part, hit.hp);  // her hand goes there on the ground
		const float push = deathPush_ * (rule.Has("push") ? rule.Value("push", 1.0f) : 0.0f);
		if (push > 0.0f && (dir.x != 0.0f || dir.y != 0.0f)) {
			float       comp[3]{}, comv[3]{};
			dl.nm_agent_get_com(a.agent, comp, comv);
			const float along = comv[0] * dir.x + comv[1] * dir.y;
			const V3    perp{ comv[0] - dir.x * along, comv[1] - dir.y * along, 0.0f };
			const float sp = std::max(push * Rand(0.8f, 1.2f), along);  // running away from him: she keeps it
			const V3    shift{ dir.x * sp + perp.x * 0.3f - comv[0], dir.y * sp + perp.y * 0.3f - comv[1], 0.0f };
			if (a.IsRagdolled() || a.takeover) {
				a.kicks.push_back({ -1, shift, {} });
				a.speedCap = deathMaxSpeed_;
			} else {
				const float imp[3]{ shift.x * 60.0f, shift.y * 60.0f, 0.0f };  // about her weight
				dl.nm_agent_apply_push(a.agent, cp, imp);
			}
			logger::info("  dying: moving {:.2f} {:.2f} -> {:.2f} {:.2f} m/s (away from {}, {:.1f} m/s)", comv[0], comv[1], comv[0] + shift.x,
				comv[1] + shift.y, from, sp);
		}
		const float d[3]{ dir.x, dir.y, dir.z };
		// badly wounded, not dead on the spot: at no health the shot relaxes every muscle in 0.5 s (the flop). Wounded, she
		// reaches for the wound and her muscles fade over the fall
		if (rule.base == "shot") {
			const float health = rule.Value("shot", dyingHealth_);
			if (dl.nm_agent_task_shot(a.agent, a.world, nullptr, hit.part, hit.hp, d, health) < 0) {
				logger::error("  shot task: {}", LastError());
			} else {
				logger::info("  dying: shot task at health {:.0f} on part {}, hit from {}", health, hit.part, from);
			}
		}
		// now and then the arms go out to break the fall (the shot only catches it at full health)
		const bool catches = Rand(0.0f, 1.0f) < chance("catch");
		if (catches) {
			dl.nm_msg_begin(a.agent, "catchFall");
			dl.nm_msg_set_bool(a.agent, "start", 1);
			dl.nm_msg_send(a.agent, a.world);
		}
		// then: a weak writhe on the ground now and then, and limp after it
		const std::string plan = PlanDying(a, rule, a.age + dyingReact_, a.age + Rand(limpMin_, limpMax_));
		logger::info("  dying plan: {}{}limp after {:.1f} s at the latest", catches ? "breaking the fall, " : "", plan, a.ground.startAt - a.age);
	}

}
