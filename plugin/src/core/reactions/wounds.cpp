// Wounds that stay (reactions/wounds.h): where a hit went in, and what it weakens until it heals.
#include "shared.h"

namespace delirium
{
	void Engine::NoteHurt(Active& a, int a_part, const float* a_at)
	{
		float pp[3]{}, pq[4]{};
		dl.nm_agent_get_part_transform(a.agent, a_part, pp, pq);
		a.hurtPart = a_part;
		a.hurtAt = Rot(Conj(Q{ pq[0], pq[1], pq[2], pq[3] }), V3{ a_at[0] - pp[0], a_at[1] - pp[1], a_at[2] - pp[2] });
	}

	// the caller puts them on her body (ApplyWounds), after its task
	void Engine::Wound(Active& a, RE::Actor* a_actor, int a_part, const float* a_at, float a_amount, std::string& a_how)
	{
		NoteHurt(a, a_part, a_at);
		const WoundSite site = SiteOf(a_part);
		if (!woundsOn_ || a_amount <= 0.0f || site == WoundSite::None) {
			return;
		}
		// the healed ones go; hers heals on from now
		std::scoped_lock wl(woundsLock_);
		std::erase_if(wounds_, [&](const auto& w) { return w.second.Left(healTime_) <= 0.0f; });
		auto&       w = wounds_[a_actor->GetFormID()];
		const float k = w.Left(healTime_);
		w.legL *= k;
		w.legR *= k;
		w.gut *= k;
		w.armL *= k;
		w.armR *= k;
		w.at = std::chrono::steady_clock::now();
		w.part = a.hurtPart;
		w.local = a.hurtAt;
		const float leg = legWound_ * a_amount;
		const float arm = armWound_ * a_amount;
		switch (site) {
		case WoundSite::LegL:
			w.legL = std::min(maxWound_, w.legL + leg);
			break;
		case WoundSite::LegR:
			w.legR = std::min(maxWound_, w.legR + leg);
			break;
		case WoundSite::Hips:
			w.legL = std::min(maxWound_, w.legL + 0.5f * leg);
			w.legR = std::min(maxWound_, w.legR + 0.5f * leg);
			break;
		case WoundSite::Gut:
			w.gut = std::min(maxWound_, w.gut + gutWound_ * a_amount);
			break;
		case WoundSite::ArmL:
			w.armL = std::min(maxWound_, w.armL + arm);
			break;
		case WoundSite::ArmR:
			w.armR = std::min(maxWound_, w.armR + arm);
			break;
		case WoundSite::None:
			break;
		}
		if (site != WoundSite::None) {
			a_how += fmt::format(", wounded (legs {:.2f}/{:.2f}, arms {:.2f}/{:.2f}, gut {:.2f})", w.legL, w.legR, w.armL, w.armR, w.gut);
		}
	}

	void Engine::ApplyWounds(Active& a, RE::Actor* a_actor)
	{
		if (!woundsOn_) {
			return;
		}
		Wounds w;
		{
			std::scoped_lock wl(woundsLock_);
			const auto       it = wounds_.find(a_actor->GetFormID());
			if (it == wounds_.end()) {
				return;
			}
			w = it->second;
		}
		if (a.hurtPart < 0 && w.part >= 0) {
			a.hurtPart = w.part;
			a.hurtAt = w.local;
		}
		ApplyWounds(a, w);
	}

	void Engine::ApplyWounds(Active& a, const Wounds& w)
	{
		// Delirium's injury: those joints' muscles at (1 - amount) of their strength, until it is sent again. Queued for
		// the next step, so after any task (a task stops every behaviour, the queue with them)
		const float k = w.Left(healTime_);
		const auto  injure = [&](const char* a_mask, float a_amount) {
			dl.nm_msg_begin(a.agent, "injury");
			dl.nm_msg_set_string(a.agent, "mask", a_mask);
			dl.nm_msg_set_float(a.agent, "amount", a_amount);
			if (dl.nm_msg_send(a.agent, a.world) < 0) {
			    logger::error("  injury {}: {}", a_mask, LastError());
			}
		};
		injure("ll", w.legL * k);
		injure("lr", w.legR * k);
		injure("us", w.gut * k);
		injure("ul", w.armL * k);
		injure("ur", w.armR * k);
	}
}
