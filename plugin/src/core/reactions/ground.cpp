// What she does on the ground (reactions/ground.h). Alive, once she is down: writhing, rolling, curled up, clutching
// her wound or still until Skyrim's get-up. Dying: her hand on the wound for a while, a weak writhe, her legs kicking
// and twitching as they give out, then she slumps: the body first, the arms, the head last, then limp. The phases are
// planned here and started by StepGround, every update, when they are due.
#include "shared.h"

namespace delirium
{
	namespace
	{
		void Stop(NmAgent* a_agent, NmWorld* a_world, EnvState& a_env)
		{
			dl.nm_msg_begin(a_agent, "stopAllBehaviours");
			dl.nm_msg_send(a_agent, a_world);
			a_env.stairs = false;
			a_env.stairsStill = 0.0f;
			a_env.water = false;
		}

		// these joints (null: all) let go by a_relaxation %, holding the pose they are in or not
		void Relax(NmAgent* a_agent, NmWorld* a_world, const char* a_mask, float a_relaxation, bool a_hold)
		{
			dl.nm_msg_begin(a_agent, "bodyRelax");
			dl.nm_msg_set_bool(a_agent, "start", 1);
			if (a_mask) {
				dl.nm_msg_set_string(a_agent, "mask", a_mask);
			}
			dl.nm_msg_set_float(a_agent, "relaxation", a_relaxation);
			dl.nm_msg_set_float(a_agent, "damping", 1.0f);
			dl.nm_msg_set_bool(a_agent, "holdPose", a_hold);
			if (dl.nm_msg_send(a_agent, a_world) < 0) {
				logger::error("  bodyRelax {}: {}", a_mask ? a_mask : "fb", LastError());
			}
		}

		std::vector<std::string> Split(const std::string& a_list)
		{
			std::vector<std::string> out;
			for (std::size_t i = 0; i <= a_list.size();) {
				const std::size_t j = std::min(a_list.find(',', i), a_list.size());
				if (j > i) {
					out.push_back(a_list.substr(i, j - i));
				}
				i = j + 1;
			}
			return out;
		}
	}

	std::vector<GroundPhase> Engine::DownPhases(Active& a)
	{
		auto&       g = a.ground;
		const float o = g.oomph;
		const int   el = g.element;
		if (el == kFire) {
			g.downFor = std::max(g.downFor, burnTime_ + 0.5f * o);
		}
		// the reaction table: down.element, down (by default from [Down] fFoetalChance, and fClutchChance when she is hurt)
		std::string key = "(fFoetalChance, fClutchChance)";
		auto        found = FindRule({ std::string("down.") + ElementName(el), "down" }, key);
		const float clutch = a.hurtPart >= 0 ? clutchChance_ : 0.0f, rest = 1.0f - clutch;
		const Rule  rule = found ? *found :
		                           ParseRule(fmt::format("clutch:{}, foetal:{}, writhe:{}, roll:{}", clutch, foetalChance_ * rest,
									   (1.0f - foetalChance_) * 0.6f * rest, (1.0f - foetalChance_) * 0.4f * rest));
		static constexpr GroundAct kActs[]{ GroundAct::Writhe, GroundAct::Roll, GroundAct::Foetal, GroundAct::Still, GroundAct::Clutch };
		const int   mode = Choose(rule, { "writhe", "roll", "foetal", "still", "clutch" });  // -1: writhe
		GroundPhase first;
		first.act = kActs[mode < 0 ? 0 : mode];
		first.time = g.downFor;
		// amplitude, period: harder, bigger and faster (the row's amp / period fix them: fire 2.2 / 0.4, shock 1.3 / 0.3)
		first.amp = rule.Value("amp", 0.8f + 0.6f * o);
		first.period = rule.Value("period", 1.1f - 0.4f * o);
		first.shock = rule.Has("shock");
		first.shiver = rule.Has("shiver");
		first.part = a.hurtPart;
		first.local = a.hurtAt;
		first.why = fmt::format("[{}: {}]", key, rule.text);
		GroundPhase still;
		still.act = GroundAct::Still;
		still.why = "still now";
		return { first, still };
	}

	std::string Engine::PlanDying(Active& a, const Rule& a_rule, float a_downFrom, float a_limpAt)
	{
		auto& g = a.ground;
		g.Stop();
		g.dying = true;
		g.startAt = a_limpAt;
		// each by the die row's chance, else [Deaths]' (writhe: the default row carries fWritheChance)
		const auto  roll = [&](std::string_view n, float a_or) { return Rand(0.0f, 1.0f) < (a_rule.Has(n) ? a_rule.Value(n, 1.0f) : a_or); };
		std::string plan;
		bool        didActive = false;
		if (a_rule.Has("shock")) {
			GroundPhase sh;
			sh.act = GroundAct::Shock;
			sh.dying = true;
			sh.time = Rand(1.2f, 2.2f);
			g.phases.push_back(sh);
			plan += "shock convulsion, ";
			didActive = true;
		} else if (a_rule.Has("shiver")) {
			GroundPhase fr;
			fr.act = GroundAct::Freeze;
			fr.dying = true;
			fr.time = Rand(1.4f, 2.4f);
			g.phases.push_back(fr);
			plan += "frost shiver, ";
			didActive = true;
		}
		if (!didActive && roll("agony", agonyChance_)) {
			// a hand on the wound, looking at her killer, her legs drawn up and pushing weakly
			GroundPhase c;
			c.act = GroundAct::Clutch;
			c.dying = true;
			c.time = Rand(agonyMin_, std::max(agonyMin_, agonyMax_));
			c.part = a.hurtPart;
			c.local = a.hurtAt;
			g.phases.push_back(c);
			plan += "agony, ";
			didActive = true;
		}
		if (!didActive && roll("writhe", 0.0f)) {
			GroundPhase w;
			w.act = GroundAct::Writhe;
			w.dying = true;
			w.roll = a_rule.Has("roll");
			w.time = Rand(1.0f, 2.0f);
			w.stiffness = Rand(9.0f, 12.0f);
			w.period = a_rule.Value("period", -1.0f);
			w.period = w.period > 0.0f ? w.period : Rand(2.0f, 4.0f);
			w.amp = a_rule.Value("amp", -1.0f);
			w.amp = w.amp >= 0.0f ? w.amp : Rand(0.7f, 1.3f);
			g.phases.push_back(w);
			plan += w.roll ? "burn roll, " : "writhe, ";
		}
		if (roll("throes", throesChance_)) {
			// her legs kick and twitch as they give out, weaker each time, the rest of her loose
			GroundPhase s;
			s.act = GroundAct::Spasm;
			s.dying = true;
			s.amp = Rand(0.25f, 0.4f);
			s.time = Rand(0.6f, 1.0f);
			g.phases.push_back(s);
			s.stop = false;
			s.amp *= 0.45f;
			s.time = Rand(0.8f, 1.4f);
			g.phases.push_back(s);
			plan += "leg spasms, ";
		}
		if (roll("slump", slumpChance_)) {
			// the body and legs let go first, then the arms, the head last: it rolls
			const std::pair<const char*, float> kStages[]{ { "us,lb", Rand(0.4f, 0.8f) }, { "ua", Rand(0.4f, 0.8f) }, { "un", Rand(0.3f, 0.6f) } };
			bool first = true;
			for (const auto& [masks, t] : kStages) {
				GroundPhase s;
				s.act = GroundAct::Slump;
				s.dying = true;
				s.stop = first;
				s.masks = masks;
				s.time = t;
				g.phases.push_back(s);
				first = false;
			}
			plan += "slump, ";
		}
		GroundPhase limp;
		limp.act = GroundAct::Limp;
		limp.dying = true;
		limp.relax = a_rule.Has("relax") ? std::clamp(a_rule.Value("relax", 80.0f), 0.0f, 100.0f) : Rand(60.0f, 100.0f);
		g.phases.push_back(limp);
		// anything before limp starts once she is down (and the dying shot has played), at the latest when she would go limp
		if (g.phases.size() > 1) {
			g.downFrom = a_downFrom;
		}
		return plan;
	}

	void Engine::StepGround(Active& a, RE::Actor* a_actor, bool a_fallen)
	{
		auto& g = a.ground;
		// a corpse's phases play in Skyrim's ragdoll only, and not while she is dead on her feet
		if (g.dying && (!a.IsRagdolled() || a.IsPinned())) {
			return;
		}
		if (g.Planned()) {
			if (a.age < g.startAt && !(g.downFrom >= 0.0f && a_fallen && a.age >= g.downFrom)) {
				return;
			}
			g.startAt = g.downFrom = -1.0f;
			if (!g.dying) {
				// alive: what took her down picks it now; the fire, the current or the cold run on in it, not beside it
				g.phases = DownPhases(a);
				g.next = 0;
				Stop(a.agent, a.world, a.env);
				if (a.chillUntil >= 0.0f) {
					dl.nm_msg_begin(a.agent, "configureBalanceReset");
					dl.nm_msg_send(a.agent, a.world);
				}
				a.burnUntil = a.shockUntil = a.chillUntil = -1.0f;
			}
		} else if (!g.Running() || a.age < g.phaseEnd) {
			return;
		}
		if (g.next >= g.phases.size()) {
			g.phaseEnd = -1.0f;
			return;
		}
		const GroundPhase& p = g.phases[g.next++];
		const bool         last = g.next >= g.phases.size();
		g.phaseEnd = !last && p.time >= 0.0f ? a.age + p.time : -1.0f;
		g.ended = last;
		StartPhase(a, a_actor, p);
	}

	void Engine::Clutch(Active& a, const GroundPhase& p)
	{
		dl.nm_msg_begin(a.agent, "injuredOnGround");
		dl.nm_msg_set_bool(a.agent, "start", 1);
		if (p.part >= 0) {
			const float l[3]{ p.local.x, p.local.y, p.local.z };
			dl.nm_msg_set_int(a.agent, "numInjuries", 1);
			dl.nm_msg_set_int(a.agent, "injury1Component", p.part);
			dl.nm_msg_set_vec3(a.agent, "injury1LocalPosition", l);
		}
		if (auto by = a.by.get(); by && by.get() != a.actor.get().get()) {
			float look[3]{};
			LookAt(a, by.get(), look);
			dl.nm_msg_set_vec3(a.agent, "attackerPos", look);
		}
		dl.nm_msg_set_bool(a.agent, "strongRollForce", !p.dying && a.ground.oomph > 0.5f);
		if (dl.nm_msg_send(a.agent, a.world) < 0) {
			logger::error("  injuredOnGround: {}", LastError());
		}
	}

	void Engine::StartPhase(Active& a, RE::Actor* a_actor, const GroundPhase& p)
	{
		const auto id = a_actor->GetFormID();
		const auto partName = [&] { return p.part >= 0 ? rig_[static_cast<std::size_t>(p.part)].name : std::string("belly"); };
		switch (p.act) {
		case GroundAct::Shock:
			Stop(a.agent, a.world, a.env);
			dl.nm_msg_begin(a.agent, "electrocute");
			dl.nm_msg_set_bool(a.agent, "start", 1);
			dl.nm_msg_set_bool(a.agent, "applyStiffness", 1);
			dl.nm_msg_set_float(a.agent, "stunMag", Rand(0.4f, 0.55f));
			dl.nm_msg_set_float(a.agent, "stunInterval", 0.07f);
			dl.nm_msg_set_float(a.agent, "largeMult", 3.0f);
			dl.nm_msg_set_float(a.agent, "directionRandomness", 0.6f);
			if (dl.nm_msg_send(a.agent, a.world) < 0) {
				logger::error("  dying shock: {}", LastError());
			}
			logger::info("{:08X}: dying: shock convulsion for {:.1f} s", id, p.time);
			return;
		case GroundAct::Freeze:
			Stop(a.agent, a.world, a.env);
			dl.nm_msg_begin(a.agent, "bodyFoetal");
			dl.nm_msg_set_bool(a.agent, "start", 1);
			dl.nm_msg_set_float(a.agent, "stiffness", 9.0f);
			dl.nm_msg_set_float(a.agent, "dampingFactor", 1.4f);
			dl.nm_msg_set_float(a.agent, "asymmetry", Rand(0.1f, 0.5f));
			dl.nm_msg_set_float(a.agent, "backTwist", Rand(-0.3f, 0.3f));
			dl.nm_msg_set_int(a.agent, "randomSeed", static_cast<int>(Rand(1.0f, 999.0f)));
			dl.nm_msg_send(a.agent, a.world);
			dl.nm_msg_begin(a.agent, "electrocute");
			dl.nm_msg_set_bool(a.agent, "start", 1);
			dl.nm_msg_set_bool(a.agent, "applyStiffness", 0);
			dl.nm_msg_set_float(a.agent, "stunMag", 0.12f);
			dl.nm_msg_set_float(a.agent, "stunInterval", 0.05f);
			dl.nm_msg_set_float(a.agent, "largeMult", 1.5f);
			dl.nm_msg_set_float(a.agent, "directionRandomness", 0.4f);
			dl.nm_msg_send(a.agent, a.world);
			logger::info("{:08X}: dying: curled shivering for {:.1f} s", id, p.time);
			return;
		case GroundAct::Limp:
			Stop(a.agent, a.world, a.env);
			Relax(a.agent, a.world, nullptr, p.relax, false);
			logger::info("{:08X}: dying: limp (relaxation {:.0f})", id, p.relax);
			return;
		case GroundAct::Spasm:
			if (p.stop) {
				Stop(a.agent, a.world, a.env);
				Relax(a.agent, a.world, nullptr, 55.0f, true);
			}
			dl.nm_msg_begin(a.agent, "electrocute");
			dl.nm_msg_set_bool(a.agent, "start", 1);
			dl.nm_msg_set_bool(a.agent, "applyStiffness", 0);  // keep the relaxed dying body instead of stiffening to 12
			dl.nm_msg_set_float(a.agent, "stunMag", p.amp);
			dl.nm_msg_set_float(a.agent, "stunInterval", Rand(0.1f, 0.18f));
			dl.nm_msg_set_float(a.agent, "largeMult", 2.0f);
			dl.nm_msg_set_float(a.agent, "largeMinTime", 0.3f);
			dl.nm_msg_set_float(a.agent, "largeMaxTime", 0.8f);
			dl.nm_msg_set_float(a.agent, "directionRandomness", 0.7f);
			for (const char* n : { "leftArm", "rightArm", "spine", "neck" }) {
				dl.nm_msg_set_bool(a.agent, n, 0);
			}
			if (dl.nm_msg_send(a.agent, a.world) < 0) {
				logger::error("  leg spasm: {}", LastError());
			}
			logger::info("{:08X}: dying: leg spasm ({:.2f} m/s kicks) for {:.1f} s", id, p.amp, p.time);
			return;
		case GroundAct::Slump:
			if (p.stop) {
				// what played before stops; hold loosely (never stiffer than Spasm's 55% relax) as each group lets go
				Stop(a.agent, a.world, a.env);
				Relax(a.agent, a.world, nullptr, 60.0f, true);
			}
			for (const auto& m : Split(p.masks)) {
				Relax(a.agent, a.world, m.c_str(), 95.0f, false);
			}
			logger::info("{:08X}: dying: slump, {} let go, for {:.1f} s", id, p.masks, p.time);
			return;
		case GroundAct::Writhe:
			if (p.dying) {
				Stop(a.agent, a.world, a.env);
				dl.nm_msg_begin(a.agent, "bodyWrithe");
				dl.nm_msg_set_bool(a.agent, "start", 1);
				for (const char* n : { "armStiffness", "legStiffness", "backStiffness" }) {
					dl.nm_msg_set_float(a.agent, n, p.stiffness);
				}
				for (const char* n : { "armPeriod", "legPeriod", "backPeriod" }) {
					dl.nm_msg_set_float(a.agent, n, p.period * Rand(0.8f, 1.2f));
				}
				for (const char* n : { "armAmplitude", "legAmplitude", "backAmplitude", "kneeAmplitude", "elbowAmplitude" }) {
					dl.nm_msg_set_float(a.agent, n, p.amp * Rand(0.8f, 1.2f));
				}
				for (const char* n : { "armDamping", "legDamping", "backDamping" }) {
					dl.nm_msg_set_float(a.agent, n, 1.0f);
				}
				dl.nm_msg_set_bool(a.agent, "rollOverFlag", p.roll);
				dl.nm_msg_send(a.agent, a.world);
				logger::info("{:08X}: dying: {} (stiffness {:.1f}, period {:.1f} s) for {:.1f} s", id, p.roll ? "burn roll" : "writhe", p.stiffness, p.period, p.time);
				return;
			}
			break;
		case GroundAct::Clutch:
			if (p.dying) {
				Stop(a.agent, a.world, a.env);
				Clutch(a, p);
				logger::info("{:08X}: dying: agony, a hand on the {}, for {:.1f} s", id, partName(), p.time);
				return;
			}
			break;
		case GroundAct::Still:
			if (p.time < 0.0f) {
				// the end of her reaction: still, Skyrim gets her up
				Stop(a.agent, a.world, a.env);
				dl.nm_msg_begin(a.agent, "bodyRelax");
				dl.nm_msg_set_bool(a.agent, "start", 1);
				dl.nm_msg_send(a.agent, a.world);
				logger::info("{:08X}: down: {}", id, p.why);
				return;
			}
			break;
		default:
			break;
		}
		// alive, her reaction once down (the stop came with the start, StepGround)
		if (p.act == GroundAct::Clutch) {
			Clutch(a, p);
		} else {
			if (p.act == GroundAct::Still) {
				dl.nm_msg_begin(a.agent, "bodyRelax");
				dl.nm_msg_set_bool(a.agent, "start", 1);
			} else if (p.act == GroundAct::Foetal) {
				dl.nm_msg_begin(a.agent, "bodyFoetal");
				dl.nm_msg_set_bool(a.agent, "start", 1);
				dl.nm_msg_set_float(a.agent, "asymmetry", Rand(0.0f, 0.6f));
				dl.nm_msg_set_float(a.agent, "backTwist", Rand(-0.5f, 0.5f));
				dl.nm_msg_set_int(a.agent, "randomSeed", static_cast<int>(Rand(1.0f, 999.0f)));
			} else {
				dl.nm_msg_begin(a.agent, "bodyWrithe");
				dl.nm_msg_set_bool(a.agent, "start", 1);
				dl.nm_msg_set_string(a.agent, "mask", "fb");
				dl.nm_msg_set_float(a.agent, "armAmplitude", p.amp);
				dl.nm_msg_set_float(a.agent, "legAmplitude", p.amp);
				dl.nm_msg_set_float(a.agent, "backAmplitude", p.amp);
				dl.nm_msg_set_float(a.agent, "armPeriod", p.period * Rand(0.85f, 1.15f));
				dl.nm_msg_set_float(a.agent, "legPeriod", p.period * Rand(0.85f, 1.15f));
				dl.nm_msg_set_float(a.agent, "backPeriod", p.period * Rand(0.85f, 1.15f));
				dl.nm_msg_set_bool(a.agent, "rollOverFlag", p.act == GroundAct::Roll);
			}
			if (dl.nm_msg_send(a.agent, a.world) < 0) {
				logger::error("  down: {}", LastError());
			}
		}
		// the current, or the cold's shiver, on top
		if (p.shock || p.shiver) {
			dl.nm_msg_begin(a.agent, "electrocute");
			dl.nm_msg_set_bool(a.agent, "start", 1);
			if (!p.shock) {
				dl.nm_msg_set_bool(a.agent, "applyStiffness", 0);  // frost shiver keeps bodyFoetal's stiffness
			}
			dl.nm_msg_set_float(a.agent, "stunMag", p.shock ? Rand(0.4f, 0.55f) : 0.12f);
			dl.nm_msg_set_float(a.agent, "stunInterval", p.shock ? 0.07f : 0.05f);
			dl.nm_msg_set_float(a.agent, "largeMult", p.shock ? 3.0f : 1.5f);
			dl.nm_msg_set_float(a.agent, "directionRandomness", 0.5f);
			dl.nm_msg_send(a.agent, a.world);
		}
		const std::string how = p.act == GroundAct::Clutch    ? fmt::format("clutching the {}", partName()) :
		                        p.act == GroundAct::Writhe    ? std::string("writhing") :
		                        p.act == GroundAct::Roll      ? std::string("rolling") :
		                        p.act == GroundAct::Foetal    ? std::string("curled up") :
		                                                        std::string("lying still");
		logger::info("{:08X}: down: {} {}{} for {:.1f} s", id, p.why, how, p.shock ? ", convulsing" : p.shiver ? ", shivering" : "", p.time);
	}
}
