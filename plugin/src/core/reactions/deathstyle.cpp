// How she dies on her feet (reactions/deathstyle.h): picked at the killing blow, run while she is pinned (Delirium
// leads, Skyrim's ragdoll follows its pose). Offline check of the same behaviours on the fitted body:
// fit-test/examples/deaths.rs.
#include "shared.h"

namespace delirium
{
	namespace
	{
		// Delirium's parts: 0 pelvis, 1-6 the legs, 7-8 the lower spine, 11 neck, 12 head, 13 / 17 the clavicles
		constexpr int kNeck = 11, kClavicleL = 13, kClavicleR = 17;

		const char* SiteName(int a_part)
		{
			return a_part == kNeck || a_part == kHead ? "head" :
			       a_part >= 0 && a_part <= 6         ? "legs" :
			       a_part == 7 || a_part == 8         ? "gut" :
			                                            "chest";
		}

		V3 PartAt(NmAgent* a_agent, int a_part)
		{
			float p[3]{}, q[4]{};
			dl.nm_agent_get_part_transform(a_agent, a_part, p, q);
			return { p[0], p[1], p[2] };
		}

		V3 Flat(const V3& v)
		{
			const float l = std::sqrt(v.x * v.x + v.y * v.y);
			return l > 1e-4f ? V3{ v.x / l, v.y / l, 0.0f } : V3{};
		}

		V3 Turn(const V3& v, float a_rad)
		{
			const float c = std::cos(a_rad), s = std::sin(a_rad);
			return { v.x * c - v.y * s, v.x * s + v.y * c, 0.0f };
		}

		// her left, and her front as Delirium's behaviours read it (the clavicles across, crossed with up)
		V3 Left(NmAgent* a_agent) { return Flat(Sub(PartAt(a_agent, kClavicleL), PartAt(a_agent, kClavicleR))); }
		V3 Front(NmAgent* a_agent)
		{
			const V3 l = Left(a_agent);
			return { l.y, -l.x, 0.0f };
		}

		// on her back: her chest faces up (the clavicles across, crossed with her spine)
		bool OnBack(NmAgent* a_agent)
		{
			const V3    s = Sub(PartAt(a_agent, kClavicleL), PartAt(a_agent, kClavicleR));
			const V3    sp = Sub(PartAt(a_agent, kNeck), PartAt(a_agent, 0));
			const V3    f{ s.y * sp.z - s.z * sp.y, s.z * sp.x - s.x * sp.z, s.x * sp.y - s.y * sp.x };
			const float l = std::sqrt(f.x * f.x + f.y * f.y + f.z * f.z);
			return l > 1e-4f && f.z / l > 0.5f;
		}

		void Send(NmAgent* a_agent, NmWorld* a_world, const char* a_what)
		{
			if (dl.nm_msg_send(a_agent, a_world) < 0) {
				logger::error("  {}: {}", a_what, LastError());
			}
		}

		void StopAll(NmAgent* a_agent, NmWorld* a_world)
		{
			dl.nm_msg_begin(a_agent, "stopAllBehaviours");
			dl.nm_msg_send(a_agent, a_world);
		}

		void Crawl(NmAgent* a_agent, NmWorld* a_world, const V3& a_to, float a_stiffness, float a_speed)
		{
			const float to[3]{ a_to.x, a_to.y, a_to.z };
			dl.nm_msg_begin(a_agent, "learnedCrawl");
			dl.nm_msg_set_bool(a_agent, "start", 1);
			dl.nm_msg_set_float(a_agent, "stiffness", a_stiffness);
			dl.nm_msg_set_float(a_agent, "speed", a_speed);
			dl.nm_msg_set_vec3(a_agent, "targetPosition", to);
			Send(a_agent, a_world, "learnedCrawl");
		}
	}

	void Engine::PickDeathStyle(Active& a, int a_part, bool a_fromBehind)
	{
		auto& f = a.feet;
		if (f.picked) {
			return;
		}
		f.picked = true;
		// the reaction table: headshots keep death.head; hits from behind / backstabs try death.back before death.site, then death
		const char* site = SiteName(a_part);
		const bool  head = a_part == kNeck || a_part == kHead;
		std::string key = "(none: fight)";
		const auto  row = (!head && a_fromBehind) ? FindRule({ "death.back", std::string("death.") + site, "death" }, key)
		                                          : FindRule({ std::string("death.") + site, "death" }, key);
		const int   i = row ? Choose(*row, { kDeathStyles[0], kDeathStyles[1], kDeathStyles[2], kDeathStyles[3], kDeathStyles[4] }) : -1;
		f.style = i < 0 ? DeathStyle::Fight : static_cast<DeathStyle>(i);
		logger::info("  dying on her feet, hit in the {}{}: {} [{}: {}]", site, a_fromBehind ? " from behind" : "", StyleName(f.style), key, row ? row->text : "");
	}

	std::optional<Engine::Rule> Engine::StyleRow(const Active& a, std::string& a_key) const
	{
		return FindRule({ std::string("stand.lethal.") + StyleName(a.feet.style) }, a_key);
	}

	void Engine::StartDeathStyle(Active& a, RE::Actor* a_actor, const V3& a_dir)
	{
		auto& f = a.feet;
		if (!f.picked || f.started) {
			return;
		}
		f.started = true;
		f.away = Flat(a_dir);
		if (f.away.x == 0.0f && f.away.y == 0.0f) {
			f.away = Scl(Front(a.agent), -1.0f);  // no way the blow went: back from where she faces
		}
		const auto id = a_actor->GetFormID();
		switch (f.style) {
		case DeathStyle::Fight:
			return;  // the row's collapse
		case DeathStyle::Flop:
			a.collapseAt = -1.0f;  // the shot at no health lets every muscle go
			logger::info("{:08X}: dying on her feet: flop", id);
			return;
		case DeathStyle::Stagger:
			{
				// Delirium's staggerFall: step-by-step weakening legs, random push-off stagger steps, progressive lean
				// until her legs give out (the collapse after it in case she stays up)
				const int   steps = static_cast<int>(Rand(3.0f, 6.99f));
				const float dur = Rand(2.0f, 3.2f);
				const V3    d = Turn(f.away, Rand(-0.6f, 0.6f));
				const V3    lookAt = Add(PartAt(a.agent, 0), Scl(d, 2.5f));
				const float lp[3]{ lookAt.x, lookAt.y, lookAt.z };
				dl.nm_msg_begin(a.agent, "staggerFall");
				dl.nm_msg_set_bool(a.agent, "start", 1);
				dl.nm_msg_set_float(a.agent, "lowerBodyStiffness", 11.0f);
				dl.nm_msg_set_float(a.agent, "lowerBodyStiffnessEnd", 3.0f);
				dl.nm_msg_set_int(a.agent, "stepsTillStartEnd", steps);
				dl.nm_msg_set_float(a.agent, "timeStartEnd", dur);
				dl.nm_msg_set_float(a.agent, "rampTimeToEndValues", 1.5f);
				dl.nm_msg_set_float(a.agent, "staggerStepProb", 0.65f);
				dl.nm_msg_set_float(a.agent, "leanInDirMaxF", 0.25f);
				dl.nm_msg_set_float(a.agent, "leanInDirMaxB", 0.18f);
				dl.nm_msg_set_vec3(a.agent, "headLookPos", lp);
				Send(a.agent, a.world, "staggerFall");
				a.collapseAt = a.age + dur + 1.5f;
				logger::info("{:08X}: dying on her feet: staggering on ({} steps / {:.1f} s staggerFall), collapsing in {:.1f} s at the latest", id, steps, dur,
					a.collapseAt - a.age);
				return;
			}
		case DeathStyle::Knees:
			a.collapseAt = -1.0f;
			f.step = 1;
			f.at = a.age + Rand(0.3f, 0.7f);  // the blow's stumble first
			logger::info("{:08X}: dying on her feet: her knees go in {:.1f} s", id, f.at - a.age);
			return;
		case DeathStyle::Crawl:
			a.collapseAt = a.age + Rand(0.4f, 0.8f);  // the collapse drops her (update.cpp), forward (step 1)
			f.step = 1;
			f.at = a.collapseAt;
			logger::info("{:08X}: dying on her feet: down in {:.1f} s, then crawling away", id, f.at - a.age);
			return;
		}
	}

	StyleStep Engine::StepDeathStyle(Active& a, bool a_down)
	{
		auto&       f = a.feet;
		const auto  id = a.pinId;
		const V3    head = PartAt(a.agent, kHead);
		const float headArr[3]{ head.x, head.y, head.z };
		const float headAbove = head.z - GroundZ(a, headArr);
		const bool  down = a_down || headAbove < 0.6f;
		if (f.style == DeathStyle::Knees) {
			if (f.step == 1) {
				if (a.age < f.at) {
					return StyleStep::Holds;
				}
				// she sinks onto her knees, hangs there looking at her killer, then topples forward or to a side
				const float hold = Rand(1.5f, 3.0f), sit = Rand(0.0f, 0.6f), slump = Rand(0.3f, 0.7f);
				const float side = Rand(0.0f, 1.0f);
				const V3    fall = side < 0.5f ? V3{} : Scl(Left(a.agent), side < 0.75f ? 1.0f : -1.0f);
				const float fd[3]{ fall.x, fall.y, 0.0f };
				StopAll(a.agent, a.world);
				a.burnUntil = a.shockUntil = a.chillUntil = -1.0f;
				dl.nm_msg_begin(a.agent, "kneel");
				dl.nm_msg_set_bool(a.agent, "start", 1);
				dl.nm_msg_set_float(a.agent, "holdTime", hold);
				dl.nm_msg_set_float(a.agent, "sit", sit);
				dl.nm_msg_set_float(a.agent, "slump", slump);
				dl.nm_msg_set_vec3(a.agent, "fallDirection", fd);
				Send(a.agent, a.world, "kneel");
				if (auto by = a.by.get(); by && by.get() != a.actor.get().get()) {
					float look[3]{};
					LookAt(a, by.get(), look);
					dl.nm_msg_begin(a.agent, "headLook");
					dl.nm_msg_set_bool(a.agent, "start", 1);
					dl.nm_msg_set_vec3(a.agent, "pos", look);
					dl.nm_msg_set_float(a.agent, "stiffness", 6.0f);
					dl.nm_msg_set_float(a.agent, "damping", 1.0f);
					dl.nm_msg_set_bool(a.agent, "alwaysLook", 1);
					Send(a.agent, a.world, "headLook");
				}
				f.step = 2;
				f.at = a.age + 0.5f + hold + 1.2f;  // the kneel's drop, hold and topple
				logger::info("{:08X}: dying on her feet: on her knees for {:.1f} s (sitting back {:.1f}), then toppling {}", id, hold, sit,
					side < 0.5f ? "forward" : side < 0.75f ? "to her left" : "to her right");
				return StyleStep::Holds;
			}
			if (f.step == 2) {
				// over once the topple is, or sooner with her face on the floor (a blow knocked her over)
				if (a.age < f.at && headAbove > 0.45f) {
					return StyleStep::Holds;
				}
				f.step = 3;
				return StyleStep::Down;
			}
			return StyleStep::Free;
		}
		if (f.style == DeathStyle::Crawl) {
			switch (f.step) {
			case 1:
				// the collapse (update.cpp) as her strength goes: she pitches forward with it
				if (a.age >= f.at && !down) {
					const V3    fw = Front(a.agent);
					const float dir[3]{ fw.x, fw.y, 0.0f };
					dl.nm_msg_begin(a.agent, "leanInDirection");
					dl.nm_msg_set_float(a.agent, "leanAmount", 0.4f);
					dl.nm_msg_set_vec3(a.agent, "dir", dir);
					Send(a.agent, a.world, "crawl lean");
					const V3    c = PartAt(a.agent, kChest);
					const float at[3]{ c.x, c.y, c.z }, imp[3]{ fw.x * 25.0f, fw.y * 25.0f, 0.0f };
					dl.nm_agent_apply_push(a.agent, at, imp);
					f.step = 2;
					f.at = a.age + 3.0f;
				} else if (down) {
					f.step = 2;
					f.at = a.age + 3.0f;
				}
				return StyleStep::Holds;
			case 2:
				// once down, a moment to settle; still up after 3 s (caught herself): no crawl, the usual checks
				if (down) {
					f.step = 3;
					f.at = a.age + 0.3f;
				} else if (a.age >= f.at) {
					f.step = 6;
					logger::info("{:08X}: dying on her feet: never went down, no crawl", id);
					return StyleStep::Free;
				}
				return StyleStep::Holds;
			case 3:
				{
					if (a.age < f.at) {
						return StyleStep::Holds;
					}
					if (OnBack(a.agent)) {
						f.step = 6;
						logger::info("{:08X}: dying on her feet: down on her back, no crawl", id);
						return StyleStep::Down;
					}
					// the way her head points, swung off her killer when it points at them (she can't turn round)
					const V3 pelvis = PartAt(a.agent, 0);
					V3       h = Flat(Sub(PartAt(a.agent, kNeck), pelvis));
					if (h.x * f.away.x + h.y * f.away.y < 0.0f) {
						h = Turn(h, (h.x * f.away.y - h.y * f.away.x > 0.0f ? 1.0f : -1.0f) * 1.05f);
					}
					const float stiff = Rand(7.0f, 9.0f), speed = Rand(0.5f, 0.7f);
					StopAll(a.agent, a.world);
					a.burnUntil = a.shockUntil = a.chillUntil = -1.0f;
					Crawl(a.agent, a.world, Add(pelvis, Scl(h, 3.0f)), stiff, speed);
					f.away = h;
					f.step = 4;
					f.at = a.age + Rand(2.5f, 4.0f);
					logger::info("{:08X}: dying on her feet: crawling away (stiffness {:.1f}, {:.2f} cycles/s) for {:.1f} s", id, stiff, speed, f.at - a.age);
					return StyleStep::Holds;
				}
			case 4:
				{
					if (a.age < f.at) {
						return StyleStep::Holds;
					}
					// weaker: a pause (the crawl's crouch), then slower
					Crawl(a.agent, a.world, Add(PartAt(a.agent, 0), Scl(f.away, 2.0f)), 5.5f, 0.35f);
					f.step = 5;
					f.at = a.age + Rand(1.5f, 2.5f);
					logger::info("{:08X}: dying on her feet: crawling slower for {:.1f} s", id, f.at - a.age);
					return StyleStep::Holds;
				}
			case 5:
				if (a.age < f.at) {
					return StyleStep::Holds;
				}
				f.step = 6;
				return StyleStep::Down;
			default:
				return StyleStep::Free;
			}
		}
		return StyleStep::Free;
	}
}
