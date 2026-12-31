// Body meets body ([Bodies]): NPCs' ragdoll bodies are in Skyrim's Havok world while they stand (body/world.cpp), so a
// thrown or falling body stops against them, and a body that comes at a standing NPC hard enough (Havok's own contact
// on her bodies, body/contacts.cpp) is a blow on her:
// she reacts in Delirium like to any other blow. The body that does it is one Skyrim has ragdolled, or one Delirium
// has on its feet (its Havok bodies follow Delirium's pose, body/drive.cpp). The one on its feet is stopped by the
// others' bodies inside Delirium's own physics: they go into her step as capsules (Others), each frame, from where
// Skyrim's world has them. Two NPCs Delirium has on their feet each meet the other's bodies that way.
#include "shared.h"

#include "body/world.h"

namespace delirium
{
	namespace
	{
		constexpr float       kNear = 250.0f;         // game units between the two actors: worth looking at their bodies
		// a standing NPC's bodies are in Skyrim's world only while someone Delirium has is this near (matches [Collision]
		// fRadius), and until this long after: everyone else is exactly as Skyrim has them
		constexpr float       kReach = 600.0f;        // game units (~8.6 m)
		constexpr std::size_t kMaxWorldBodies = 8;    // max standing NPCs with ragdolls added to Havok simultaneously
		constexpr auto        kCalm = std::chrono::seconds(3);
		constexpr float       kLinkSettle = 0.1f;     // s after upright LinkBodies before her bodies can trigger BodyHit
		constexpr float       kMostOverlap = 0.05f;   // m another's capsule may be inside one of her parts: deeper, it is thinned
		                                              // (seen: a capsule 0.3 m inside her threw her arm out at 9 m/s)

		V3 Pt(const float* p) { return { p[0], p[1], p[2] }; }
		float Dot(const V3& a, const V3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

		// between segments p1-q1 and p2-q2
		float SegDist(const V3& p1, const V3& q1, const V3& p2, const V3& q2)
		{
			const V3    d1 = Sub(q1, p1), d2 = Sub(q2, p2), r = Sub(p1, p2);
			const float a = Dot(d1, d1), e = Dot(d2, d2), f = Dot(d2, r);
			float       s = 0.0f, t = 0.0f;
			if (a > 1e-9f && e > 1e-9f) {
				const float b = Dot(d1, d2), c = Dot(d1, r), den = a * e - b * b;
				s = den > 1e-9f ? std::clamp((b * f - c * e) / den, 0.0f, 1.0f) : 0.0f;
				t = (b * s + f) / e;
				if (t < 0.0f) {
					t = 0.0f;
					s = std::clamp(-c / a, 0.0f, 1.0f);
				} else if (t > 1.0f) {
					t = 1.0f;
					s = std::clamp((b - c) / a, 0.0f, 1.0f);
				}
			} else if (a > 1e-9f) {
				s = std::clamp(-Dot(d1, r) / a, 0.0f, 1.0f);
			} else if (e > 1e-9f) {
				t = std::clamp(f / e, 0.0f, 1.0f);
			}
			const V3 d = Sub(Add(p1, Scl(d1, s)), Add(p2, Scl(d2, t)));
			return std::sqrt(Dot(d, d));
		}

		// on her feet in Skyrim's eyes: her bodies belong in the world, and a body can strike her
		bool Stands(RE::Actor* a)
		{
			return !Engine::Get().Excluded(a) && !a->IsDead() && !a->IsDisabled() && a->Get3D(false) && !a->IsInRagdollState() &&
			       a->AsActorState()->GetKnockState() == RE::KNOCK_STATE_ENUM::kNormal;
		}
	}

	bool Engine::Upright(RE::Actor* a_actor, bool* a_settled)
	{
		auto act = FindActive(a_actor);
		if (!act) {
			return false;
		}
		std::scoped_lock al(act->mtx);
		if (act->released || !act->IsUpright()) {
			return false;
		}
		if (a_settled) {
			// skip artificial DriveToTargets snap velocity in the first ~6 frames right after upright LinkBodies
			*a_settled = !act->sky.linked || act->age - act->linkedAge >= kLinkSettle;
		}
		return true;
	}

	bool Engine::Busy(const RE::NiPoint3& a_at, float a_within)
	{
		if (g_count.load(std::memory_order_relaxed) == 0) {
			return false;
		}
		std::shared_lock rl(activeMapLock_);
		for (const auto& [id, a] : activeById_) {
			const auto p = a->actor.get();
			if (p && p->GetPosition().GetDistance(a_at) <= a_within) {
				return true;
			}
		}
		return false;
	}

	void Engine::Others(const std::shared_ptr<Active>& a_act, RE::Actor* a_actor, bool a_upright)
	{
		if (!a_act) {
			return;
		}
		// 11 floats each (nm_agent_set_others): the ends, radius, velocity, and 1: gives way like a body (the overlap is
		// shared; anyone on their feet), 0: solid (Skyrim's ragdoll carries it, a corpse). Lightweight proxy capsules
		// (1 standing pillar when upright, 1-2 bone capsules when seated/crouched) avoid locking Havok graphs and keep
		// solver contact counts small.
		std::vector<float> caps;
		if (a_upright && bodies_) {
			const auto put = [&](const world::Capsule& c, float a_body) {
				caps.insert(caps.end(), { c.a.x, c.a.y, c.a.z, c.b.x, c.b.y, c.b.z, c.radius, c.vel.x, c.vel.y, c.vel.z, a_body });
			};
			const auto myPos = a_actor->GetPosition();
			for (const auto& h : world::Added()) {
				const auto t = h.get();
				if (!t || t.get() == a_actor || !t->Get3D(false) || t->IsDisabled() || t->GetPosition().GetDistance(myPos) > kNear) {
					continue;
				}
				const float body = (t->IsDead() || t->IsInRagdollState()) && !DeadOnFeet(t.get()) ? 0.0f : 1.0f;
				for (const auto& c : world::Proxy(t.get())) {
					put(c, body);
				}
			}
			// the player: Skyrim moves them and nothing of hers can, so solid (1 standing pillar, or bone proxy if down/seated)
			if (auto* pc = RE::PlayerCharacter::GetSingleton();
				pc && pc->Get3D(false) && !pc->IsOnMount() && pc->GetPosition().GetDistance(myPos) <= kNear) {
				for (const auto& c : world::Proxy(pc)) {
					put(c, 0.0f);
				}
			}
		}
		std::scoped_lock al(a_act->mtx);
		auto&            a = *a_act;
		if (a.released) {
			return;
		}
		if (a.IsDown()) {
			caps.clear();  // she went down since
		}
		// into her physics frame (metres from her origin), and none deeper than kMostOverlap inside her as she is now
		std::array<float, 21 * 11> mine{};
		const int                  parts = caps.empty() ? 0 : std::min(dl.nm_agent_get_capsules(a.agent, mine.data(), 21), 21);
		for (std::size_t k = 0; k + 10 < caps.size(); k += 11) {
			float* o = caps.data() + k;
			for (int i = 0; i < 2; ++i) {
				o[i * 3] -= a.origin.x * kUnit;
				o[i * 3 + 1] -= a.origin.y * kUnit;
				o[i * 3 + 2] -= a.origin.z * kUnit;
			}
			float deep = 0.0f;
			for (int i = 0; i < parts; ++i) {
				const float* m = mine.data() + i * 11;
				deep = std::max(deep, m[6] + o[6] - SegDist(Pt(m), Pt(m + 3), Pt(o), Pt(o + 3)));
			}
			if (deep > kMostOverlap) {
				o[6] = std::max(0.02f, o[6] - (deep - kMostOverlap));
			}
		}
		const int n = static_cast<int>(caps.size() / 11);
		if (trace_ && n != a.others) {
			logger::info("{:08X}: {} bodies of others near her in her physics (were {})", a_actor->GetFormID(), n, a.others);
		}
		if (n > 0 || a.others > 0) {
			dl.nm_agent_set_others(a.agent, caps.data(), n);
		}
		a.others = n;
	}

	void Engine::Meet(RE::Actor* a_actor)
	{
		auto act = Excluded(a_actor) ? nullptr : FindActive(a_actor);
		bool upright = false;
		if (act) {
			std::scoped_lock al(act->mtx);
			upright = !act->released && act->IsUpright();
		}
		if (act) {
			Others(act, a_actor, upright);
		}
		if (!bodies_) {
			// switched off: everything back as Skyrim had it, once
			if (world::Changed() && !leaving_.exchange(true)) {
				g_tasks->AddTask([]() {
					world::Leave();
					Engine::Get().leaving_ = false;
				});
			}
			return;
		}
		if (!ready_ || a_actor->IsPlayerRef()) {
			return;
		}
		Touched();
		// lock-free fast path: when nobody is active in Delirium and no standing ragdolls are in Havok, do zero work
		const bool anyActive = g_count.load(std::memory_order_relaxed) != 0;
		const bool anyAdded = world::HasAdded();
		if (!anyActive && !anyAdded) {
			return;
		}
		const bool down = a_actor->IsInRagdollState() && !upright;  // dead on her feet: Skyrim's ragdoll, but Delirium has her up
		if (down || !Stands(a_actor)) {
			// if we had attached Ears to her while she stood, detach them once she ragdolls/dies so Havok stops firing on her
			if (anyAdded) {
				const auto h = a_actor->CreateRefHandle();
				if (world::ClaimDetach(h)) {
					g_tasks->AddTask([h]() {
						if (const auto a = h.get()) {
							if (!a->IsDead() && !a->IsInRagdollState()) {
								world::Remove(a.get());
							} else {
								world::Detach(a.get());
							}
						}
					});
				}
			}
			return;
		}
		// her bodies are looked at twice a second, each NPC on her own clock
		{
			const auto       now = std::chrono::steady_clock::now();
			std::scoped_lock l(meetLock_);
			auto&            last = lookedAt_[a_actor->GetFormID()];
			if (now - last < std::chrono::milliseconds(500)) {
				return;
			}
			last = now;
			if (lookedAt_.size() > 256) {
				std::erase_if(lookedAt_, [&](const auto& p) { return now - p.second > std::chrono::seconds(10); });
			}
		}
		const bool in = world::InWorld(a_actor);
		const bool busy = anyActive && Busy(a_actor->GetPosition(), kReach);  // herself too, when Delirium has her
		bool       calm = false;
		{
			const auto       now = std::chrono::steady_clock::now();
			std::scoped_lock l(meetLock_);
			if (busy) {
				busyAt_[a_actor->GetFormID()] = now;
			} else if (const auto it = busyAt_.find(a_actor->GetFormID()); it == busyAt_.end() || now - it->second > kCalm) {
				calm = true;
				busyAt_.erase(a_actor->GetFormID());
			}
		}
		if (in) {
			// nobody of Delirium's near her any more: the bodies we put in go out again, and she is Skyrim's alone
			if (calm) {
				const auto h = a_actor->CreateRefHandle();
				if (world::IsAdded(h)) {
					g_tasks->AddTask([h]() {
						if (const auto a = h.get(); a && Stands(a.get()) && !Engine::Get().Upright(a.get())) {
							world::Remove(a.get());
						}
					});
				}
			}
			return;
		}
		if (!busy || world::AddedCount() >= kMaxWorldBodies) {
			return;
		}
		auto* race = a_actor->GetRace();
		if (!race || !(race->HasKeywordString("ActorTypeNPC") || Creature(a_actor)) || a_actor->IsOnMount()) {
			return;
		}
		// she stands near a Delirium body with her own bodies out of the world: in they go
		g_tasks->AddTask([h = a_actor->CreateRefHandle()]() {
			auto& e = Engine::Get();
			if (const auto a = h.get(); a && e.bodies_ && Stands(a.get()) && world::AddedCount() < kMaxWorldBodies) {
				world::Collide(e.ragdollCollide_);
				world::Add(a.get());
			}
		});
	}

	bool Engine::StruckNow(RE::FormID a_target)
	{
		const auto       now = std::chrono::steady_clock::now();
		std::scoped_lock l(meetLock_);
		auto&            last = struckAt_[a_target];
		if (now - last < std::chrono::duration<float>(bodyRepeat_)) {
			return false;
		}
		last = now;
		if (struckAt_.size() > 256) {
			std::erase_if(struckAt_, [&](const auto& p) { return now - p.second > std::chrono::seconds(10); });
		}
		return true;
	}

	void Engine::Touched()
	{
		for (const auto& t : world::Touches()) {
			auto* target = RE::TESForm::LookupByID<RE::Actor>(t.who);
			auto* by = t.by ? RE::TESForm::LookupByID<RE::Actor>(t.by) : nullptr;
			// a ragdolled body, or one Delirium has on its feet, against one who stands. Skyrim's keyframed ragdoll
			// bodies keep Havok's moving quality (seen: 4), so Havok reports the contact between two of them too
			if (!target || !by || !Stands(target)) {
				continue;
			}
			// (one Delirium has on her feet too: the other's bodies only stop her in its physics, they do not push her)
			bool       settled = true;
			const bool feet = Upright(by, &settled);
			if (feet && !settled) {
				continue;  // ignore first-frame DriveToTargets snap right after upright LinkBodies
			}
			if (!feet && !by->IsInRagdollState()) {
				continue;
			}
			// the body has to come at her: her own walk into one that lies still is not a strike
			const float least = feet ? stumbleSpeed_ : bodySpeed_;
			const float speed = t.vel.Length();
			if (t.coming < 0.5f * least || speed < least || !StruckNow(t.who)) {
				continue;
			}
			if (AtActiveCap() && !FindActive(target)) {
				continue;  // avoid chain-reaction cascades past the active NPC cap
			}
			logger::info("{:08X}'s body ({}) strikes {:08X} at {:.1f} m/s ({:.1f} towards her), Havok's contact", t.by, feet ? "on her feet" : "ragdolled", t.who, speed,
				t.closing);
			g_tasks->AddTask([th = target->CreateRefHandle(), bh = by->CreateRefHandle(), at = t.at, vel = t.vel]() {
				if (const auto hit = th.get()) {
					Engine::Get().BodyHit(hit.get(), bh.get().get(), at / kUnit, vel);
				}
			});
		}
	}

	void Engine::BodyHit(RE::Actor* a_target, RE::Actor* a_by, const RE::NiPoint3& a_at, const RE::NiPoint3& a_vel)
	{
		if (!ready_ || !Eligible(a_target, "body", true) || a_target->IsInRagdollState() ||
			a_target->AsActorState()->GetKnockState() != RE::KNOCK_STATE_ENUM::kNormal) {
			return;
		}
		const float speed = a_vel.Length();
		if (speed < 0.1f) {
			return;
		}
		Blow b;
		b.what = "body";
		b.type = kBlowBump;
		b.by = a_by && a_by != a_target ? RE::ActorPtr(a_by) : RE::ActorPtr{};
		b.at = a_at;
		b.exact = true;
		b.dir = { a_vel.x / speed, a_vel.y / speed, a_vel.z / speed };
		// a limb or a torso at that speed: some 12 kg behind it, no more than a hard shove
		// (seen: a thrown body arrives at 11 m/s; 25 per m/s knocked her flat every time)
		b.push = std::min(bodyPush_ * speed, bodyMaxPush_);
		b.note = fmt::format("{:08X}'s body at {:.1f} m/s", a_by ? a_by->GetFormID() : 0, speed);
		React(a_target, b);
	}
}
