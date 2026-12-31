// The core's own patches and event sink, put back when it unloads: UpdateActor3DPosition, projectile impacts,
// the hit event.
#include "shared.h"
#include <RE/H/hkbBlendingTransitionEffect.h>
#include <RE/H/hkbClipGenerator.h>
#include <RE/H/hkbGeneratorOutput.h>
#include <limits>

namespace delirium
{
	// Skyrim's Actor::UpdateActor3DPosition (vtable slot 0x11F) puts the 3D root on the actor's position, heading and
	// controller tilt. Going ragdoll it moves the actor from her feet to the ragdoll's root bone and tilts it (50+ units,
	// 90+ deg) after we wrote the bones: every bone would follow for a frame, and bone physics (CBPC, SMP) whips.
	// Patched in the actor's own vtable by the core and put back when it unloads.
	namespace
	{
		using Update3DFn = void (*)(RE::Actor*);
		std::uintptr_t* g_vtSlot{};
		Update3DFn      g_origUpdate3D{};

		void Update3DHook(RE::Actor* a_actor)
		{
			g_origUpdate3D(a_actor);
			if (Engine::Busy()) {
				Engine::Get().AfterRootMove(a_actor);
			}
		}
		void PatchSlot(std::uintptr_t* a_slot, std::uintptr_t a_value)
		{
			DWORD old{};
			VirtualProtect(a_slot, sizeof(*a_slot), PAGE_EXECUTE_READWRITE, &old);
			*a_slot = a_value;
			VirtualProtect(a_slot, sizeof(*a_slot), old, &old);
		}
	}

	void HookUpdate3D(RE::Actor* a_actor)
	{
		if (g_vtSlot) {
			return;
		}
		auto* vt = *reinterpret_cast<std::uintptr_t**>(a_actor);
		g_vtSlot = vt + 0x11F;
		g_origUpdate3D = reinterpret_cast<Update3DFn>(*g_vtSlot);
		PatchSlot(g_vtSlot, reinterpret_cast<std::uintptr_t>(&Update3DHook));
		logger::info("hooked UpdateActor3DPosition (vtable {:X}, was {:X})", reinterpret_cast<std::uintptr_t>(vt),
			reinterpret_cast<std::uintptr_t>(g_origUpdate3D));
	}
	void UnhookUpdate3D()
	{
		if (g_vtSlot) {
			PatchSlot(g_vtSlot, reinterpret_cast<std::uintptr_t>(g_origUpdate3D));
			g_vtSlot = nullptr;
		}
	}


	// IDXGISwapChain::Present (vtable slot 8) of Skyrim's window: the end of a render frame (main thread, Skyrim counts
	// the next one right after it), where body/show.cpp hands the renderer the poses finished since. Patched by the core
	// like UpdateActor3DPosition and put back when it unloads.
	namespace
	{
		using PresentFn = HRESULT (*)(void*, UINT, UINT);
		std::uintptr_t* g_presentSlot{};
		PresentFn       g_origPresent{};

		HRESULT PresentHook(void* a_chain, UINT a_sync, UINT a_flags)
		{
			PublishShown();
			return g_origPresent(a_chain, a_sync, a_flags);
		}
	}

	void HookPresent()
	{
		if (g_presentSlot) {
			return;
		}
		auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
		auto* chain = renderer ? renderer->GetRuntimeData().renderWindows[0].swapChain : nullptr;
		if (!chain) {
			logger::warn("Present not hooked (no swap chain): her meshes draw each pose as soon as it is done");
			return;
		}
		auto* vt = *reinterpret_cast<std::uintptr_t**>(chain);
		g_presentSlot = vt + 8;
		g_origPresent = reinterpret_cast<PresentFn>(*g_presentSlot);
		PatchSlot(g_presentSlot, reinterpret_cast<std::uintptr_t>(&PresentHook));
		g_atPresent = true;
		logger::info("hooked Present (vtable {:X}, was {:X})", reinterpret_cast<std::uintptr_t>(vt), reinterpret_cast<std::uintptr_t>(g_origPresent));
	}
	void UnhookPresent()
	{
		if (!g_presentSlot) {
			return;
		}
		g_atPresent = false;
		if (*g_presentSlot == reinterpret_cast<std::uintptr_t>(&PresentHook)) {
			PatchSlot(g_presentSlot, reinterpret_cast<std::uintptr_t>(g_origPresent));
		} else {
			// another mod hooked Present over ours since and calls ours on: this copy of the core stays loaded (with no NPC
			// left, its hook only passes Present on)
			HMODULE self{};
			GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&PresentHook), &self);
			logger::warn("Present hooked over ours by another mod: this core stays loaded");
		}
		g_presentSlot = nullptr;
	}


	// Projectiles. AddImpact (vtable slot 0xBD) is where an arrow or a spell's missile or beam meets something: what,
	// where and how fast (the velocity comes in reversed for arrows; it is checked against the shooter). Skyrim's hit
	// (TESHitEvent) comes after it, without a point, and says what hit (bow, spell) and whether it landed (not blocked).
	// Flame projectiles (Flames, Frostbite, Sparks: a stream, hits every frame) are left out. Patched by the core like
	// UpdateActor3DPosition and put back when it unloads.
	namespace
	{
		using AddImpactFn = std::uintptr_t (*)(RE::Projectile*, RE::TESObjectREFR*, const RE::NiPoint3&, const RE::NiPoint3&, RE::hkpCollidable*, std::int32_t,
			std::uint32_t);
		struct Impact
		{
			RE::ObjectRefHandle                   target;
			RE::NiPoint3                          at, vel;  // game units, units/s
			bool                                  spell{};  // a missile or beam (else an arrow)
			std::chrono::steady_clock::time_point when;
		};
		constexpr std::array<const char*, 3> kProjNames{ "ArrowProjectile", "MissileProjectile", "BeamProjectile" };
		std::array<std::uintptr_t*, 3>       g_impactSlot{};
		std::array<AddImpactFn, 3>           g_origImpact{};
		std::mutex                           g_impactLock;
		std::vector<Impact>                  g_impacts;  // projectiles on actors, the last 2 s

		// what it returns passes through untouched (the game's may be a pointer)
		template <int K>
		std::uintptr_t ImpactHook(RE::Projectile* a_proj, RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_at, const RE::NiPoint3& a_vel, RE::hkpCollidable* a_col,
			std::int32_t a_6, std::uint32_t a_7)
		{
			if (a_ref && a_ref->Is(RE::FormType::ActorCharacter)) {
				// trace: impacts on actors
				if (Engine::Tracing()) {
					logger::info("{} impact: ref {:08X} at {:.0f} {:.0f} {:.0f}, velocity {:.0f} {:.0f} {:.0f}", kProjNames[K], a_ref->GetFormID(), a_at.x, a_at.y, a_at.z,
						a_vel.x, a_vel.y, a_vel.z);
				}
				const auto       now = std::chrono::steady_clock::now();
				std::scoped_lock l(g_impactLock);
				std::erase_if(g_impacts, [&](const Impact& i) { return now - i.when > std::chrono::seconds(2); });
				g_impacts.push_back({ a_ref->GetHandle(), a_at, a_vel, K != 0, now });
			}
			return g_origImpact[K](a_proj, a_ref, a_at, a_vel, a_col, a_6, a_7);
		}
		constexpr std::array<AddImpactFn, 3> kImpactHooks{ &ImpactHook<0>, &ImpactHook<1>, &ImpactHook<2> };
	}

	bool RecentImpact(RE::TESObjectREFR* a_ref, float a_maxAge, RE::NiPoint3& a_at, RE::NiPoint3& a_vel, int a_spell)
	{
		const auto       now = std::chrono::steady_clock::now();
		std::scoped_lock l(g_impactLock);
		for (auto it = g_impacts.rbegin(); it != g_impacts.rend(); ++it) {
			if (std::chrono::duration<float>(now - it->when).count() <= a_maxAge && it->target.get().get() == a_ref &&
				(a_spell < 0 || it->spell == (a_spell == 1))) {
				a_at = it->at;
				a_vel = it->vel;
				return true;
			}
		}
		return false;
	}

	namespace
	{
		// a spell's element, by its damage effect's resistance or its keyword (a shout's fire breath has the keyword, not
		// always the resistance, and isn't Destruction); -1: not a destruction spell
		int Element(const RE::MagicItem* a_magic)
		{
			if (!a_magic) {
				return -1;
			}
			bool destruction = false;
			for (const auto* e : a_magic->effects) {
				const auto* m = e ? e->baseEffect : nullptr;
				if (!m) {
					continue;
				}
				switch (m->data.resistVariable) {
				case RE::ActorValue::kResistFire:
					return Engine::kFire;
				case RE::ActorValue::kResistFrost:
					return Engine::kFrost;
				case RE::ActorValue::kResistShock:
					return Engine::kShock;
				default:
					break;
				}
				if (m->HasKeywordString("MagicDamageFire")) {
					return Engine::kFire;
				}
				if (m->HasKeywordString("MagicDamageFrost")) {
					return Engine::kFrost;
				}
				if (m->HasKeywordString("MagicDamageShock")) {
					return Engine::kShock;
				}
				destruction |= m->data.associatedSkill == RE::ActorValue::kDestruction;
			}
			return destruction ? Engine::kMagic : -1;
		}

		std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> g_lastSpellHit;  // hit sink thread only

		bool Staggers(const RE::MagicItem* a_magic)
		{
			if (a_magic) {
				for (const auto* e : a_magic->effects) {
					if (e && e->baseEffect && e->baseEffect->HasArchetype(RE::EffectSetting::Archetype::kStagger)) {
						return true;
					}
				}
			}
			return false;
		}

		// a spell's strongest stagger effect (0: none). Unrelenting Force: Fus 0.75, Fus Ro 1.25, Fus Ro Dah 1.52 (vanilla;
		// mods raise them): from about 1.5 Skyrim knocks down, the one thing in a shout's data that says it throws
		float StaggerOf(const RE::MagicItem* a_magic)
		{
			float s = 0.0f;
			if (a_magic) {
				for (const auto* e : a_magic->effects) {
					if (e && e->baseEffect && e->baseEffect->HasArchetype(RE::EffectSetting::Archetype::kStagger)) {
						s = std::max(s, e->effectItem.magnitude);
					}
				}
			}
			return s;
		}

		// a voice power's words, 1-3: which of its shout's variations it is (Unrelenting Force: Fus 13E09, Fus Ro 13F39,
		// Fus Ro Dah 13F3A; dragons' and mods' shouts the same way). 0: no shout has it. The shouts read once (hit sink thread)
		int ShoutWord(const RE::MagicItem* a_magic)
		{
			static std::unordered_map<const RE::MagicItem*, int> words;
			static bool                                          read = false;
			if (!read) {
				read = true;
				if (auto* dh = RE::TESDataHandler::GetSingleton()) {
					for (auto* shout : dh->GetFormArray<RE::TESShout>()) {
						for (int i = 0; shout && i < static_cast<int>(RE::TESShout::VariationIDs::kTotal); ++i) {
							if (const auto* spell = shout->variations[i].spell) {
								words.emplace(spell, i + 1);
							}
						}
					}
				}
				logger::info("shouts: {} spells by word", words.size());
			}
			const auto it = words.find(a_magic);
			return it != words.end() ? it->second : 0;
		}

		// a spell's health damage (its harmful health effects' magnitudes; perks and resistances left out)
		float SpellDamage(const RE::MagicItem* a_magic)
		{
			float d = 0.0f;
			if (a_magic) {
				for (const auto* e : a_magic->effects) {
					const auto* m = e ? e->baseEffect : nullptr;
					if (m && m->data.primaryAV == RE::ActorValue::kHealth && m->IsDetrimental()) {
						d += e->effectItem.magnitude;
					}
				}
			}
			return d;
		}

		struct HitSink : RE::BSTEventSink<RE::TESHitEvent>
		{
			RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* a_event, RE::BSTEventSource<RE::TESHitEvent>*) override
			{
				// (its projectile is 0 in this setup: what hit is known by the source, a bow or a spell, and the impact)
				if (Engine::Tracing() && a_event && a_event->target) {
					// trace: every hit
					auto* sf = RE::TESForm::LookupByID(a_event->source);
					logger::info("hit: target {:08X} cause {:08X} source {:08X} ('{}', type {}) projectile {:08X} flags {:X}", a_event->target->GetFormID(),
						a_event->cause ? a_event->cause->GetFormID() : 0, a_event->source, sf ? sf->GetName() : "", sf ? static_cast<int>(sf->GetFormType()) : -1,
						a_event->projectile, static_cast<int>(a_event->flags.underlying()));
				}
				if (!a_event || !a_event->target || a_event->flags.any(RE::TESHitEvent::Flag::kHitBlocked)) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto* target = a_event->target->As<RE::Actor>();
				if (Engine::Get().Excluded(target)) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto* src = RE::TESForm::LookupByID(a_event->source);
				// her last hit, for a spell or shout (a weapon's came already with its HitData); an explosion's own hit
				// (no damage) keeps the spell's that set it off
				if (auto* cause = a_event->cause ? a_event->cause->As<RE::Actor>() : nullptr; cause && !(src && src->GetFormType() == RE::FormType::Explosion)) {
					const RE::MagicItem* magic = src ? src->As<RE::MagicItem>() : nullptr;
					if (auto* w = src ? src->As<RE::TESObjectWEAP>() : nullptr; w && w->IsStaff()) {
						magic = w->formEnchanting;
					}
					LastHit h;
					h.when = std::chrono::steady_clock::now();
					h.from = cause->GetHandle();
					h.damage = SpellDamage(magic);
					h.element = Element(magic);
					h.shout = magic && magic->GetSpellType() == RE::MagicSystem::SpellType::kVoicePower;
					h.word = h.shout ? ShoutWord(magic) : 0;
					h.stagger = h.shout ? StaggerOf(magic) : 0.0f;
					RecordHit(target->GetFormID(), h);
				}
				int  kind = -1;
				bool channel = false;  // a concentration spell: hits as long as it is held
				bool staggers = false;  // a spell with a stagger effect: always brings her in, like any stagger
				bool breath = false;    // a shout's fire / frost / shock: a cone, no missile to wait for
				if (auto* w = src ? src->As<RE::TESObjectWEAP>() : nullptr) {
					if (w->IsBow() || w->IsCrossbow()) {
						kind = Engine::kArrow;
					} else if (w->IsStaff()) {
						kind = Element(w->formEnchanting);  // a staff: its spell is its enchantment
						channel = w->formEnchanting && w->formEnchanting->GetCastingType() == RE::MagicSystem::CastingType::kConcentration;
						staggers = Staggers(w->formEnchanting);
					}
				} else if (auto* m = src ? src->As<RE::MagicItem>() : nullptr) {
					kind = Element(m);
					channel = m->GetCastingType() == RE::MagicSystem::CastingType::kConcentration;
					staggers = Staggers(m);
					breath = m->GetSpellType() == RE::MagicSystem::SpellType::kVoicePower &&
					         (kind == Engine::kFire || kind == Engine::kFrost || kind == Engine::kShock);
				}
				if (kind < 0) {
					return RE::BSEventNotifyControl::kContinue;  // a melee hit, a heal, a ward, ...
				}
				const bool spell = kind != Engine::kArrow;
				if (spell && !channel) {
					// a spell sends one hit per effect, all at once: one reaction
					const auto now = std::chrono::steady_clock::now();
					auto&      last = g_lastSpellHit[target->GetFormID()];
					if (now - last < std::chrono::milliseconds(300)) {
						return RE::BSEventNotifyControl::kContinue;
					}
					last = now;
				}
				// a spell's hit comes before its missile's impact is recorded: look for it a frame later
				g_tasks->AddTask([h = target->GetHandle(), c = a_event->cause ? a_event->cause->GetHandle() : RE::ObjectRefHandle{}, kind, spell, channel, staggers, breath]() {
					auto t = h.get();
					if (!t) {
						return;
					}
					if (channel) {
						RE::NiPoint3 away;
						if (auto cause = c.get()) {
							away = t->GetPosition() - cause->GetPosition();
							away.z = 0.0f;
						}
						Engine::Get().OnHit(t.get(), t->GetPosition(), away, false, kind, true, staggers);
						return;
					}
					RE::NiPoint3 at, vel;
					const bool   exact = RecentImpact(t.get(), 0.5f, at, vel, spell ? 1 : 0);
					if (Engine::Tracing()) {
						logger::info("  hit kind {}, impact {}", kind, exact);  // trace
					}
					if (spell && !exact && !breath) {
						return;  // a spell without a missile or beam: a stream, a cloak, a rune
					}
					if (!exact) {
						at = t->GetPosition();  // a breath: on her, from the shouter (below)
					}
					if (auto cause = c.get()) {
						// the way it flew must be away from the shooter (arrows: reversed); a missile's is only a unit vector, a beam's may be nothing
						const RE::NiPoint3 away = t->GetPosition() - cause->GetPosition();
						if (!exact || vel.Length() < 10.0f) {
							vel = { away.x, away.y, 0.0f };
							const float l = vel.Length();
							vel = l > 1.0f ? vel * (3000.0f / l) : RE::NiPoint3(0.0f, 3000.0f, 0.0f);
						} else if (vel.x * away.x + vel.y * away.y < 0.0f) {
							vel = -vel;
						}
					} else if (!exact) {
						return;
					}
					Engine::Get().OnHit(t.get(), at, vel, exact, kind, false, staggers);
				});
				return RE::BSEventNotifyControl::kContinue;
			}
		} g_hitSink;
		bool g_hitSinkOn = false;
	}

	// The animation event handlers that loose an arrow, fire a spell, staff or shout, or swing a weapon (slot 1,
	// ExecuteHandler): for an NPC held upright in Delirium they do nothing (body/hold.cpp)
	namespace
	{
		using HandlerFn = bool (*)(void*, RE::Actor&, const RE::BSFixedString&);
		constexpr std::size_t kGates = 6;
		std::array<std::uintptr_t*, kGates> g_gateSlot{};
		std::array<HandlerFn, kGates>       g_origGate{};

		template <std::size_t K>
		bool GateHook(void* a_this, RE::Actor& a_actor, const RE::BSFixedString& a_event)
		{
			if (HoldsCombat(&a_actor)) {
				return true;
			}
			return g_origGate[K](a_this, a_actor, a_event);
		}
		constexpr std::array<HandlerFn, kGates> kGateHooks{ &GateHook<0>, &GateHook<1>, &GateHook<2>, &GateHook<3>, &GateHook<4>, &GateHook<5> };

		void HookGates()
		{
			// arrow release, left/right hand spell fire (staffs too), voice (shouts), right/left weapon swing
			const std::array<REL::Relocation<std::uintptr_t>, kGates> vts{ REL::Relocation<std::uintptr_t>{ RE::VTABLE_ArrowReleaseHandler[0] },
				REL::Relocation<std::uintptr_t>{ RE::VTABLE_LeftHandSpellFireHandler[0] }, REL::Relocation<std::uintptr_t>{ RE::VTABLE_RightHandSpellFireHandler[0] },
				REL::Relocation<std::uintptr_t>{ RE::VTABLE_VoiceSpellFireHandler[0] }, REL::Relocation<std::uintptr_t>{ RE::VTABLE_WeaponRightSwingHandler[0] },
				REL::Relocation<std::uintptr_t>{ RE::VTABLE_WeaponLeftSwingHandler[0] } };
			for (std::size_t k = 0; k < kGates; ++k) {
				if (g_gateSlot[k]) {
					continue;
				}
				g_gateSlot[k] = reinterpret_cast<std::uintptr_t*>(vts[k].address()) + 1;
				g_origGate[k] = reinterpret_cast<HandlerFn>(*g_gateSlot[k]);
				PatchSlot(g_gateSlot[k], reinterpret_cast<std::uintptr_t>(kGateHooks[k]));
			}
			logger::info("gated {} attack/cast handlers for held NPCs", kGates);
		}
		void UnhookGates()
		{
			for (std::size_t k = 0; k < kGates; ++k) {
				if (g_gateSlot[k]) {
					PatchSlot(g_gateSlot[k], reinterpret_cast<std::uintptr_t>(g_origGate[k]));
					g_gateSlot[k] = nullptr;
				}
			}
		}
	}

	void HookArrows()
	{
		HookGates();
		const std::array<REL::Relocation<std::uintptr_t>, 3> vts{ REL::Relocation<std::uintptr_t>{ RE::VTABLE_ArrowProjectile[0] },
			REL::Relocation<std::uintptr_t>{ RE::VTABLE_MissileProjectile[0] }, REL::Relocation<std::uintptr_t>{ RE::VTABLE_BeamProjectile[0] } };
		for (std::size_t k = 0; k < 3; ++k) {
			if (g_impactSlot[k]) {
				continue;
			}
			g_impactSlot[k] = reinterpret_cast<std::uintptr_t*>(vts[k].address()) + 0xBD;
			g_origImpact[k] = reinterpret_cast<AddImpactFn>(*g_impactSlot[k]);
			PatchSlot(g_impactSlot[k], reinterpret_cast<std::uintptr_t>(kImpactHooks[k]));
			logger::info("hooked {}::AddImpact (vtable {:X}, was {:X})", kProjNames[k], vts[k].address(), reinterpret_cast<std::uintptr_t>(g_origImpact[k]));
		}
		if (auto* events = RE::ScriptEventSourceHolder::GetSingleton(); events && !g_hitSinkOn) {
			events->AddEventSink<RE::TESHitEvent>(&g_hitSink);
			g_hitSinkOn = true;
		}
	}
	void UnhookArrows()
	{
		UnhookGates();
		if (g_hitSinkOn) {
			if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
				events->RemoveEventSink<RE::TESHitEvent>(&g_hitSink);
			}
			g_hitSinkOn = false;
		}
		for (std::size_t k = 0; k < 3; ++k) {
			if (g_impactSlot[k]) {
				PatchSlot(g_impactSlot[k], reinterpret_cast<std::uintptr_t>(g_origImpact[k]));
				g_impactSlot[k] = nullptr;
			}
		}
		std::scoped_lock l(g_impactLock);
		g_impacts.clear();
	}

	// ---- Layer 2: native Havok ragdoll -> get-up transition smoothing (works for all NPCs, creatures, and get-up mods).
	// Vanilla Skyrim's 0_master.hkx runs a jarring 2-phase get-up:
	//   Phase 1 (MatchAndSendGetup, 0.50 s): PoweredRagdollMatching (maxForce=200, tau=0.80) violently snaps the ragdoll
	//     into Frame 0 (a flat stretched-out T-shape) and GetUpTimerMod holds it frozen for 0.50 s before firing GetUpStart.
	//   Phase 2 (GetUpFromRagdoll): GetUpStartHandler removes the ragdoll, hkbGetUpModifier aligns worldFromModel only
	//     (leaving poseLocal to hard-cut!), and the get-up clip plays from t=0.
	// Here we replace that 2-phase snap with a single continuous Havok-native pose blend (zero .hkx edits):
	//   1) Shorten GetUpTimerMod (0.50 s -> 0.02 s, 1 frame) and mute PoweredRagdollMatching (maxForce=0, tau=0 on a
	//      thread-safe stack copy) so the NPC NEVER snaps into a flat starfish on the floor.
	//   2) Snapshot the exact final ragdoll pose from hkbCharacter::poseLocal + worldFromModel (already written in animation
	//      local space by BShkbAnimationGraph::UpdateRagdoll every ragdoll frame).
	//   3) When GetUpMod (hkbGetUpModifier) activates, advance the active *getup* clip past its static flat intro
	//      (clamp(dur*0.16, 0.22, 0.34) s) so GetUpFromRagdoll starts directly in the early rising motion.
	//   4) Inside hkbGetUpModifier::Modify (vtable[23]), C2-quintic blend a_output's kPose track over 0.42 s from the exact
	//      snapshotted ragdoll pose (with bone 0 re-expressed in curWFM for 0.000 m / 0.0 deg world continuity on Frame 0)
	//      into the live rising animation. Runs inside Havok itself before PoseToNodes, FSMP/CBPC, and rendering.
	namespace
	{
		struct alignas(16) HkbPoweredRagdollControlsModifier : RE::hkbNode
		{
			bool          enable;                        // 48
			std::uint8_t  pad49[7];                      // 49
			float         maxForce;                      // 50
			float         tau;                           // 54
			float         damping;                       // 58
			float         proportionalRecoveryVelocity;  // 5C
			float         constantRecoveryVelocity;      // 60
			std::uint32_t pad64[3];                      // 64
			void*         bones;                         // 70
			std::uint64_t worldFromModelModeData;        // 78
			void*         boneWeights;                   // 80
			std::uint64_t pad88;                         // 88
		};
		static_assert(sizeof(HkbPoweredRagdollControlsModifier) == 0x90);
		static_assert(offsetof(HkbPoweredRagdollControlsModifier, maxForce) == 0x50);
		static_assert(offsetof(HkbPoweredRagdollControlsModifier, boneWeights) == 0x80);

		struct HkbTimerModifier : RE::hkbNode
		{
			bool          enable;            // 48
			std::uint8_t  pad49[7];          // 49
			float         alarmTimeSeconds;  // 50
			std::uint32_t pad54;             // 54
			std::int32_t  eventId;           // 58
			std::uint32_t pad5C;             // 5C
			void*         eventPayload;      // 60
			float         secondsElapsed;    // 68
			std::uint32_t pad6C;             // 6C
		};
		static_assert(sizeof(HkbTimerModifier) == 0x70);
		static_assert(offsetof(HkbTimerModifier, alarmTimeSeconds) == 0x50);
		static_assert(offsetof(HkbTimerModifier, secondsElapsed) == 0x68);

		struct alignas(16) HkbGetUpModifier : RE::hkbNode
		{
			bool          enable;                   // 48
			std::uint8_t  pad49[7];                 // 49
			RE::hkVector4 groundNormal;             // 50
			float         duration;                 // 60
			float         alignWithGroundDuration;  // 64
			std::int16_t  rootBoneIndex;            // 68
			std::int16_t  otherBoneIndex;           // 6A
			std::int16_t  anotherBoneIndex;         // 6C
			std::uint16_t pad6E;                    // 6E
			float         timeSinceBegin;           // 70
			float         timeStep;                 // 74
			bool          initNextModify;           // 78
			std::uint8_t  pad79[7];                 // 79
		};
		static_assert(sizeof(HkbGetUpModifier) == 0x80);
		static_assert(offsetof(HkbGetUpModifier, timeSinceBegin) == 0x70);
		static_assert(offsetof(HkbGetUpModifier, initNextModify) == 0x78);

		struct Qs
		{
			V3 t{};
			Q  q{ 0.0f, 0.0f, 0.0f, 1.0f };
			V3 s{ 1.0f, 1.0f, 1.0f };
		};

		Qs LoadQs(const RE::hkQsTransform& a)
		{
			const auto* tp = reinterpret_cast<const float*>(&a.translation);
			const auto* qp = reinterpret_cast<const float*>(&a.rotation);
			const auto* sp = reinterpret_cast<const float*>(&a.scale);
			Q           q{ qp[0], qp[1], qp[2], qp[3] };
			const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
			if (n > 1e-6f) {
				q = { q.x / n, q.y / n, q.z / n, q.w / n };
			} else {
				q = { 0.0f, 0.0f, 0.0f, 1.0f };
			}
			return { { tp[0], tp[1], tp[2] }, q, { sp[0], sp[1], sp[2] } };
		}

		void StoreQs(RE::hkQsTransform& a_out, const Qs& a_in)
		{
			auto* tp = reinterpret_cast<float*>(&a_out.translation);
			auto* qp = reinterpret_cast<float*>(&a_out.rotation);
			auto* sp = reinterpret_cast<float*>(&a_out.scale);
			tp[0] = a_in.t.x;
			tp[1] = a_in.t.y;
			tp[2] = a_in.t.z;
			tp[3] = 0.0f;
			qp[0] = a_in.q.x;
			qp[1] = a_in.q.y;
			qp[2] = a_in.q.z;
			qp[3] = a_in.q.w;
			sp[0] = a_in.s.x;
			sp[1] = a_in.s.y;
			sp[2] = a_in.s.z;
			sp[3] = 0.0f;
		}

		Qs MulQs(const Qs& a, const Qs& b)
		{
			const V3 sb{ a.s.x * b.t.x, a.s.y * b.t.y, a.s.z * b.t.z };
			return { Add(a.t, Rot(a.q, sb)), Mul(a.q, b.q), { a.s.x * b.s.x, a.s.y * b.s.y, a.s.z * b.s.z } };
		}

		Qs InvQs(const Qs& a)
		{
			const Q  iq = Conj(a.q);
			const V3 is{ std::abs(a.s.x) > 1e-5f ? 1.0f / a.s.x : 1.0f, std::abs(a.s.y) > 1e-5f ? 1.0f / a.s.y : 1.0f,
				std::abs(a.s.z) > 1e-5f ? 1.0f / a.s.z : 1.0f };
			const V3 rt = Rot(iq, { -a.t.x, -a.t.y, -a.t.z });
			return { { rt.x * is.x, rt.y * is.y, rt.z * is.z }, iq, is };
		}

		using BlendActivateFn = void (*)(RE::hkbBlendingTransitionEffect*, const RE::hkbContext&);
		using ClipActivateFn = void (*)(RE::hkbClipGenerator*, const RE::hkbContext&);
		using ClipUpdateFn = void (*)(RE::hkbClipGenerator*, const RE::hkbContext&, float);
		using ClipDeactivateFn = void (*)(RE::hkbClipGenerator*, const RE::hkbContext&);
		using TimerActivateFn = void (*)(HkbTimerModifier*, const RE::hkbContext&);
		using PoweredModifyFn = void (*)(HkbPoweredRagdollControlsModifier*, const RE::hkbContext&, RE::hkbGeneratorOutput&);
		using GetUpActivateFn = void (*)(HkbGetUpModifier*, const RE::hkbContext&);
		using GetUpModifyFn = void (*)(HkbGetUpModifier*, const RE::hkbContext&, RE::hkbGeneratorOutput&);

		std::uintptr_t*  g_blendSlot{};
		BlendActivateFn  g_origBlendActivate{};
		std::uintptr_t*  g_clipActSlot{};
		ClipActivateFn   g_origClipActivate{};
		std::uintptr_t*  g_clipUpdSlot{};
		ClipUpdateFn     g_origClipUpdate{};
		std::uintptr_t*  g_clipDeactSlot{};
		ClipDeactivateFn g_origClipDeactivate{};
		std::uintptr_t*  g_timerActSlot{};
		TimerActivateFn  g_origTimerActivate{};
		std::uintptr_t*  g_poweredSlot{};
		PoweredModifyFn  g_origPoweredModify{};
		std::uintptr_t*  g_getUpActSlot{};
		GetUpActivateFn  g_origGetUpActivate{};
		std::uintptr_t*  g_getUpModSlot{};
		GetUpModifyFn    g_origGetUpModify{};
		std::uintptr_t   g_bsGraphVt{};

		constexpr float kGetUpBlendDur = 0.42f;

		struct GetUpBlend
		{
			std::chrono::steady_clock::time_point started{};
			bool                                  inGetUp{ false };
			bool                                  hasSnap{ false };
			bool                                  syncedFrame0{ false };
			bool                                  forcedFullRate{ false };
			std::uint8_t                          savedUnk248{ 0 };
			RE::ActorHandle                       actorHandle{};
			Qs                                    prevWFM{};
			Qs                                    startRootWorld{};
			Qs                                    frame0Start0{};
			std::vector<Qs>                       startPose;
		};

		std::mutex                                                                      g_getUpLock;
		std::unordered_map<const RE::hkbCharacter*, GetUpBlend>                         g_getUpBlends;
		std::unordered_map<const RE::hkbCharacter*, std::vector<RE::hkbClipGenerator*>> g_getUpClips;

		float WrapHeading(float a_yaw)
		{
			constexpr float kTwoPi = 6.28318530718f;
			while (a_yaw < 0.0f) {
				a_yaw += kTwoPi;
			}
			while (a_yaw >= kTwoPi) {
				a_yaw -= kTwoPi;
			}
			return a_yaw;
		}

		// Force full-rate every-frame animation generation on this BShkbAnimationGraph during get-up.
		// Beyond 400 units (~5.7 m), BShkbAnimationGraph::Update (sub_140BB2370) distance-throttles Generate to
		// 0.08-0.25 s intervals and interpolates generatorOutputs[1]->[0]. If Frame 1 of get-up (when UpdateActor3DPosition
		// flips the root from tilted ragdoll ~89 deg to upright 0 deg) lands on a throttled frame, PoseToNodes does not
		// write start0 for up to 150 ms and the tilted local ragdoll pose snaps upright into the air. Setting unk248=1
		// (matching LABEL_32 in sub_140BB2370) disables distance throttling and stale-buffer interpolation until restored.
		void ForceFullRate(RE::BShkbAnimationGraph* a_graph, RE::Actor* a_actor, GetUpBlend& a_b)
		{
			if (!a_graph) {
				return;
			}
			if (!a_b.forcedFullRate) {
				a_b.savedUnk248 = a_graph->unk248;
				a_b.forcedFullRate = true;
			}
			if (a_actor) {
				a_b.actorHandle = a_actor->GetHandle();
			}
			a_graph->unk248 = 1;
			a_graph->interpolationTimeOffsets[0] = 0.0f;
			a_graph->interpolationTimeOffsets[1] = -std::numeric_limits<float>::max();
		}

		void RestoreFullRateByHandle(const RE::ActorHandle& a_handle, std::uint8_t a_saved)
		{
			if (auto actor = a_handle.get()) {
				RE::BSTSmartPointer<RE::BSAnimationGraphManager> mgr;
				if (actor->GetAnimationGraphManager(mgr) && mgr) {
					for (const auto& g : mgr->graphs) {
						if (g) {
							g->unk248 = a_saved;
						}
					}
				}
			}
		}

		// Exact upright worldFromModel that Actor::UpdateActor3DPosition (0x14069EB80) writes once GetUpStartHandler
		// zeroes bhkCharacterController::pitch/roll (knockState == 6): pos = actor->GetPosition(), rot = RotZ(yaw).
		Qs UprightActorWFM(const RE::NiPoint3& a_pos, float a_yaw)
		{
			const float   c = std::cos(a_yaw);
			const float   s = std::sin(a_yaw);
			RE::NiMatrix3 m{};
			m.entry[0][0] = c;
			m.entry[0][1] = s;
			m.entry[0][2] = 0.0f;
			m.entry[1][0] = -s;
			m.entry[1][1] = c;
			m.entry[1][2] = 0.0f;
			m.entry[2][0] = 0.0f;
			m.entry[2][1] = 0.0f;
			m.entry[2][2] = 1.0f;
			return { { a_pos.x, a_pos.y, a_pos.z }, FromMat(m), { 1.0f, 1.0f, 1.0f } };
		}

		bool ContainsCI(const char* a_hay, const char* a_needle)
		{
			if (!a_hay || !a_needle) {
				return false;
			}
			const std::size_t nLen = std::strlen(a_needle);
			for (const char* p = a_hay; *p; ++p) {
				std::size_t i = 0;
				while (i < nLen && p[i] && std::tolower(static_cast<unsigned char>(p[i])) == std::tolower(static_cast<unsigned char>(a_needle[i]))) {
					++i;
				}
				if (i == nLen) {
					return true;
				}
			}
			return false;
		}

		// Resolve real BShkbAnimationGraph from hkbCharacter (skipping temporary pose-matching sub-graphs).
		RE::BShkbAnimationGraph* GraphFromChar(const RE::hkbCharacter* a_ch)
		{
			if (!a_ch || !a_ch->behaviorGraph || !g_bsGraphVt) {
				return nullptr;
			}
			auto* graph = reinterpret_cast<RE::BShkbAnimationGraph*>(
				reinterpret_cast<std::uint8_t*>(const_cast<RE::hkbCharacter*>(a_ch)) - offsetof(RE::BShkbAnimationGraph, characterInstance));
			const auto vt = *reinterpret_cast<const std::uintptr_t*>(graph);
			if (vt != g_bsGraphVt) {
				static std::atomic<bool> loggedVt{ false };
				if (!loggedVt.exchange(true)) {
					logger::warn("get-up hook: BShkbAnimationGraph vtable mismatch: got {:X}, expected {:X}", vt, g_bsGraphVt);
				}
				return nullptr;
			}
			if (graph->behaviorGraph != a_ch->behaviorGraph.get()) {
				return nullptr;
			}
			return graph;
		}

		// Resolve living Actor + knockState from hkbContext::character.
		RE::Actor* KnockedActor(const RE::hkbContext& a_ctx, RE::KNOCK_STATE_ENUM& a_outKnock, bool a_allowNormal = false)
		{
			a_outKnock = RE::KNOCK_STATE_ENUM::kNormal;
			auto* graph = GraphFromChar(a_ctx.character);
			if (!graph) {
				return nullptr;
			}
			auto* actor = graph->holder;
			if (!actor || actor->IsDead()) {
				return nullptr;
			}
			auto* st = actor->AsActorState();
			if (!st) {
				return nullptr;
			}
			a_outKnock = st->GetKnockState();
			if (!a_allowNormal && a_outKnock == RE::KNOCK_STATE_ENUM::kNormal) {
				return nullptr;
			}
			return actor;
		}

		bool SnapshotRagdollPose(const RE::hkbCharacter* a_ch, GetUpBlend& a_b)
		{
			if (!a_ch || !a_ch->worldFromModel || !a_ch->poseLocal || a_ch->numPoseLocal <= 0 || a_ch->numPoseLocal > 512) {
				return false;
			}
			const auto n = static_cast<std::size_t>(a_ch->numPoseLocal);
			a_b.prevWFM = LoadQs(*a_ch->worldFromModel);
			a_b.startPose.resize(n);
			for (std::size_t i = 0; i < n; ++i) {
				a_b.startPose[i] = LoadQs(a_ch->poseLocal[i]);
			}
			a_b.startRootWorld = MulQs(a_b.prevWFM, a_b.startPose[0]);
			a_b.hasSnap = true;
			return true;
		}

		void TimerActivateHook(HkbTimerModifier* a_self, const RE::hkbContext& a_ctx)
		{
			g_origTimerActivate(a_self, a_ctx);
			if (!a_self) {
				return;
			}
			const char* name = a_self->name.c_str();
			if (!ContainsCI(name, "getup")) {
				return;
			}
			RE::KNOCK_STATE_ENUM ks{};
			auto*                actor = KnockedActor(a_ctx, ks, true);
			if (!actor) {
				return;
			}
			// Collapse Phase 1 (MatchAndSendGetup) to 1 frame (0.02 s) so the ragdoll never freezes into a flat T-shape.
			const float origAlarm = a_self->alarmTimeSeconds;
			a_self->alarmTimeSeconds = std::min(origAlarm, 0.02f);
			std::vector<std::pair<RE::ActorHandle, std::uint8_t>> expired;
			{
				const auto       now = std::chrono::steady_clock::now();
				std::scoped_lock l(g_getUpLock);
				for (auto it = g_getUpBlends.begin(); it != g_getUpBlends.end();) {
					if (now - it->second.started > std::chrono::seconds(5)) {
						if (it->second.forcedFullRate && it->first != a_ctx.character) {
							expired.emplace_back(it->second.actorHandle, it->second.savedUnk248);
						}
						it = g_getUpBlends.erase(it);
					} else {
						++it;
					}
				}
				auto&            b = g_getUpBlends[a_ctx.character];
				const bool       hadForced = b.forcedFullRate;
				const auto       prevSaved = b.savedUnk248;
				b = GetUpBlend{};
				b.started = now;
				if (hadForced) {
					b.forcedFullRate = true;
					b.savedUnk248 = prevSaved;
				}
				ForceFullRate(GraphFromChar(a_ctx.character), actor, b);
				SnapshotRagdollPose(a_ctx.character, b);
			}
			for (const auto& [h, saved] : expired) {
				RestoreFullRateByHandle(h, saved);
			}
			logger::info("{:08X}: get-up timer '{}' (knock {}): alarm {:.2f} -> {:.2f} s (Phase 1 bypassed)", actor->GetFormID(),
				name ? name : "?", static_cast<int>(ks), origAlarm, a_self->alarmTimeSeconds);
		}

		void PoweredModifyHook(HkbPoweredRagdollControlsModifier* a_self, const RE::hkbContext& a_ctx, RE::hkbGeneratorOutput& a_output)
		{
			if (!a_self || !a_ctx.character) {
				g_origPoweredModify(a_self, a_ctx, a_output);
				return;
			}
			const char* name = a_self->name.c_str();
			if (!ContainsCI(name, "matching") && !ContainsCI(name, "getup")) {
				g_origPoweredModify(a_self, a_ctx, a_output);
				return;
			}
			bool            mute = false;
			bool            useUprightRoot = false;
			Qs              uprightStart0{};
			std::vector<Qs> snapPose;
			{
				std::scoped_lock l(g_getUpLock);
				if (const auto it = g_getUpBlends.find(a_ctx.character); it != g_getUpBlends.end()) {
					const auto age = std::chrono::duration<float>(std::chrono::steady_clock::now() - it->second.started).count();
					if (age < 1.0f) {
						mute = true;
						// Keep muting & replacing kPose even after inGetUp becomes true: during any blending transition
						// from MatchAndSendGetup -> GetUpFromRagdoll, fromGenerator still runs PoweredModifyHook after
						// GetUpActivateHook has run; letting it pass through unmuted flashes GetUpPoseMatcher's Frame-0
						// flat T-pose. Only refresh the ragdoll snapshot before inGetUp, and once frame0Start0 is known
						// use upright-space bone 0 so fromGenerator and toGenerator agree in coordinate space.
						if (!it->second.inGetUp) {
							SnapshotRagdollPose(a_ctx.character, it->second);
						} else if (it->second.syncedFrame0) {
							useUprightRoot = true;
							uprightStart0 = it->second.frame0Start0;
						}
						snapPose = it->second.startPose;
					}
				}
			}
			if (!mute) {
				g_origPoweredModify(a_self, a_ctx, a_output);
				return;
			}
			// Mute PoweredRagdollMatching on a thread-safe stack copy so the ragdoll stays in its natural pose during the
			// 1-frame MatchAndSendGetup handoff instead of yanking limbs outward into Frame 0's starfish pose.
			alignas(16) std::byte raw[sizeof(HkbPoweredRagdollControlsModifier)];
			std::memcpy(raw, a_self, sizeof(raw));
			auto* copy = reinterpret_cast<HkbPoweredRagdollControlsModifier*>(raw);
			copy->maxForce = 0.0f;
			copy->tau = 0.0f;
			g_origPoweredModify(copy, a_ctx, a_output);

			// Also replace MatchAndSendGetup's kPose track with the live ragdoll pose so neither transition blends nor
			// buffered poses ever flash Frame 0 of GetUpPoseMatcher for a single frame.
			if (!snapPose.empty() && a_output.tracks &&
				a_output.tracks->masterHeader.numTracks > static_cast<std::int32_t>(RE::hkbGeneratorOutput::StandardTracks::kPose)) {
				const auto& poseHdr = a_output.tracks->trackHeaders[static_cast<std::size_t>(RE::hkbGeneratorOutput::StandardTracks::kPose)];
				if (poseHdr.numData > 0 && poseHdr.elementSizeBytes == sizeof(RE::hkQsTransform) &&
					(static_cast<std::uint8_t>(poseHdr.flags) & static_cast<std::uint8_t>(RE::hkbGeneratorOutput::TrackFlag::kAdditivePose)) == 0) {
					auto*             base = reinterpret_cast<std::uint8_t*>(a_output.tracks);
					auto*             posePtr = reinterpret_cast<RE::hkQsTransform*>(base + poseHdr.dataOffset);
					const std::size_t n = std::min<std::size_t>(static_cast<std::size_t>(poseHdr.numData), snapPose.size());
					for (std::size_t i = 0; i < n; ++i) {
						StoreQs(posePtr[i], (i == 0 && useUprightRoot) ? uprightStart0 : snapPose[i]);
					}
				}
			}
		}

		void GetUpActivateHook(HkbGetUpModifier* a_self, const RE::hkbContext& a_ctx)
		{
			g_origGetUpActivate(a_self, a_ctx);
			if (!a_self || !a_ctx.character) {
				return;
			}
			RE::KNOCK_STATE_ENUM ks{};
			auto*                actor = KnockedActor(a_ctx, ks, true);
			if (!actor) {
				return;
			}
			std::vector<RE::hkbClipGenerator*> clips;
			bool                               snapped = false;
			{
				const auto       now = std::chrono::steady_clock::now();
				std::scoped_lock l(g_getUpLock);
				auto&            b = g_getUpBlends[a_ctx.character];
				b.started = now;
				b.inGetUp = true;
				b.syncedFrame0 = false;
				ForceFullRate(GraphFromChar(a_ctx.character), actor, b);
				// Refresh from character->poseLocal while the ragdoll is still active (or if we have no snapshot yet);
				// once knockState has switched to kGetUp/kNormal, preserve the clean ragdoll snapshot from Phase 1.
				const bool ragdollStillActive = ks == RE::KNOCK_STATE_ENUM::kOut || ks == RE::KNOCK_STATE_ENUM::kQueued ||
				                                ks == RE::KNOCK_STATE_ENUM::kExplodeLeadIn || ks == RE::KNOCK_STATE_ENUM::kOutLeadIn;
				if (!b.hasSnap || ragdollStillActive) {
					SnapshotRagdollPose(a_ctx.character, b);
				}
				snapped = b.hasSnap;
				if (const auto cit = g_getUpClips.find(a_ctx.character); cit != g_getUpClips.end()) {
					clips = cit->second;
				}
			}
			// Advance active get-up clip(s) past their static flat T-pose intro BEFORE Frame 0 generates.
			float skipped = 0.0f;
			const char* clipName = "none";
			for (auto* clip : clips) {
				if (!clip || !clip->binding || !clip->binding->animation || !clip->animationControl) {
					continue;
				}
				const float dur = clip->binding->animation->duration;
				if (dur <= 0.6f || clip->localTime >= 0.15f) {
					continue;
				}
				const float skip = std::clamp(dur * 0.16f, 0.22f, 0.34f);
				const float speed = std::max(clip->playbackSpeed, 0.25f);
				g_origClipUpdate(clip, a_ctx, skip / speed);
				skipped = clip->localTime;
				clipName = clip->animationName.c_str() ? clip->animationName.c_str() : "?";
			}
			logger::info("{:08X}: get-up mod activate (knock {}, snap {}): clip '{}' advanced to {:.2f} s, blending over {:.2f} s",
				actor->GetFormID(), static_cast<int>(ks), snapped, clipName, skipped, kGetUpBlendDur);
		}

		void GetUpModifyHook(HkbGetUpModifier* a_self, const RE::hkbContext& a_ctx, RE::hkbGeneratorOutput& a_output)
		{
			g_origGetUpModify(a_self, a_ctx, a_output);
			if (!a_self || !a_ctx.character || !a_output.tracks) {
				return;
			}
			const float t = a_self->timeSinceBegin;
			if (t >= kGetUpBlendDur) {
				bool         hadForced = false;
				std::uint8_t saved = 0;
				{
					std::scoped_lock l(g_getUpLock);
					if (const auto it = g_getUpBlends.find(a_ctx.character); it != g_getUpBlends.end()) {
						hadForced = it->second.forcedFullRate;
						saved = it->second.savedUnk248;
						g_getUpBlends.erase(it);
					}
				}
				if (hadForced) {
					if (auto* graph = GraphFromChar(a_ctx.character)) {
						graph->unk248 = saved;
					}
				}
				return;
			}
			const auto* tracks = a_output.tracks;
			if (tracks->masterHeader.numTracks <= static_cast<std::int32_t>(RE::hkbGeneratorOutput::StandardTracks::kPose)) {
				return;
			}
			const auto& wfmHdr = tracks->trackHeaders[static_cast<std::size_t>(RE::hkbGeneratorOutput::StandardTracks::kWorldFromModel)];
			const auto& poseHdr = tracks->trackHeaders[static_cast<std::size_t>(RE::hkbGeneratorOutput::StandardTracks::kPose)];
			if (poseHdr.numData <= 0 || poseHdr.elementSizeBytes != sizeof(RE::hkQsTransform) ||
				(static_cast<std::uint8_t>(poseHdr.flags) & static_cast<std::uint8_t>(RE::hkbGeneratorOutput::TrackFlag::kAdditivePose)) != 0) {
				return;
			}
			auto*       base = reinterpret_cast<std::uint8_t*>(a_output.tracks);
			auto*       curWfmPtr = reinterpret_cast<RE::hkQsTransform*>(base + wfmHdr.dataOffset);
			auto*       posePtr = reinterpret_cast<RE::hkQsTransform*>(base + poseHdr.dataOffset);
			const auto  numBones = static_cast<std::size_t>(poseHdr.numData);

			std::scoped_lock l(g_getUpLock);
			const auto       it = g_getUpBlends.find(a_ctx.character);
			if (it == g_getUpBlends.end() || !it->second.inGetUp || !it->second.hasSnap || it->second.startPose.empty()) {
				return;
			}
			auto& b = it->second;
			RE::KNOCK_STATE_ENUM ks{};
			auto*                actor = KnockedActor(a_ctx, ks, true);
			auto*                graph = GraphFromChar(a_ctx.character);
			if (graph) {
				if (!b.forcedFullRate) {
					ForceFullRate(graph, actor, b);
				} else {
					graph->unk248 = 1;
				}
			}
			Qs curWFM = LoadQs(*curWfmPtr);
			// On Frame 0, hkbGetUpModifier::modify (0x140AF5CC0) runs hkaPoseMatchingUtility::computeReferenceFrame to
			// compute the worldFromModel aligning the get-up clip to the ragdoll's actual lying pose. That transform carries
			// both the true lying heading (yaw) and a residual pitch/roll tilt + XY shift that UpdateActor3DPosition discards
			// once GetUpStartHandler zeroes controller pitch/roll. Keep Havok's pose-matched yaw (and sync actor->data.angle.z
			// so UpdateActor3DPosition renders and finishes the get-up facing where she actually lies instead of spinning back
			// to her pre-fall heading), while making WFM upright at actor->GetPosition() so Frame 0 matches Frame 1.
			const bool isFrame0 = !b.syncedFrame0;
			if (isFrame0 && actor && wfmHdr.numData > 0 && wfmHdr.elementSizeBytes == sizeof(RE::hkQsTransform)) {
				const float oldYaw = WrapHeading(actor->GetAngleZ());
				float       alignedYaw = oldYaw;
				const V3    fwd = Rot(curWFM.q, { 0.0f, 1.0f, 0.0f });
				const float horizSq = fwd.x * fwd.x + fwd.y * fwd.y;
				if (horizSq > 0.04f) {
					alignedYaw = WrapHeading(std::atan2(fwd.x, fwd.y));
				}
				const auto  pos = actor->GetPosition();
				const V3    up = Rot(curWFM.q, { 0.0f, 0.0f, 1.0f });
				const float rawTiltDeg = std::acos(std::clamp(up.z, -1.0f, 1.0f)) * 57.29578f;
				const float rawShift = std::sqrt((curWFM.t.x - pos.x) * (curWFM.t.x - pos.x) + (curWFM.t.y - pos.y) * (curWFM.t.y - pos.y));
				float       dYaw = alignedYaw - oldYaw;
				constexpr float kPi = 3.14159265f;
				constexpr float kTwoPi = 6.28318530718f;
				if (dYaw > kPi) {
					dYaw -= kTwoPi;
				} else if (dYaw < -kPi) {
					dYaw += kTwoPi;
				}
				actor->data.angle.z = alignedYaw;
				if (g_tasks) {
					g_tasks->AddTask([h = actor->GetHandle(), alignedYaw]() {
						if (auto act = h.get()) {
							act->data.angle.z = alignedYaw;
							act->AddChange(RE::TESObjectREFR::ChangeFlags::kMoved);
						}
					});
				}
				curWFM = UprightActorWFM(pos, alignedYaw);
				StoreQs(*curWfmPtr, curWFM);
				logger::info("{:08X}: get-up frame 0 align (knock {}): yaw {:.0f} -> {:.0f} deg ({:+.0f} deg), rawTilt {:.0f} deg, rawShift {:.1f} u",
					actor->GetFormID(), static_cast<int>(ks), oldYaw * 57.29578f, alignedYaw * 57.29578f, dYaw * 57.29578f, rawTiltDeg, rawShift);
			}
			const V3    dw = Sub(curWFM.t, b.prevWFM.t);
			const float wfmDist = std::sqrt(dw.x * dw.x + dw.y * dw.y + dw.z * dw.z);  // Skyrim game units (~70 per m)
			const Qs    start0 = (wfmDist < 200.0f) ? MulQs(InvQs(curWFM), b.startRootWorld) : b.startPose[0];
			b.frame0Start0 = start0;

			const float u = std::clamp(t / kGetUpBlendDur, 0.0f, 1.0f);
			const float s = u * u * u * (u * (u * 6.0f - 15.0f) + 10.0f);  // C2 quintic smootherstep (0 -> 1)
			const float w = 1.0f - s;                                       // 1.0 at t=0 (ragdoll) -> 0.0 at t=blendDur (anim)

			const std::size_t n = std::min(numBones, b.startPose.size());
			for (std::size_t i = 0; i < n; ++i) {
				const Qs anim = LoadQs(posePtr[i]);
				const Qs src = (i == 0) ? start0 : b.startPose[i];
				Qs       blended;
				blended.t = { std::lerp(anim.t.x, src.t.x, w), std::lerp(anim.t.y, src.t.y, w), std::lerp(anim.t.z, src.t.z, w) };
				blended.q = Slerp(anim.q, src.q, w);
				blended.s = anim.s;
				StoreQs(posePtr[i], blended);
			}
			if (isFrame0) {
				b.syncedFrame0 = true;
				// Sync BShkbAnimationGraph's sibling output buffer (and reset interpolationTimeOffsets) so no buffered
				// pose from MatchAndSendGetup can ever be sampled between Frame 0 and Frame 1.
				if (graph) {
					graph->interpolationTimeOffsets[0] = 0.0f;
					graph->interpolationTimeOffsets[1] = -std::numeric_limits<float>::max();
					for (auto* other : graph->generatorOutputs) {
						if (!other || other == &a_output || !other->tracks) {
							continue;
						}
						const auto* ot = other->tracks;
						if (ot->masterHeader.numTracks <= static_cast<std::int32_t>(RE::hkbGeneratorOutput::StandardTracks::kPose)) {
							continue;
						}
						const auto& oWfmHdr = ot->trackHeaders[static_cast<std::size_t>(RE::hkbGeneratorOutput::StandardTracks::kWorldFromModel)];
						const auto& oPoseHdr = ot->trackHeaders[static_cast<std::size_t>(RE::hkbGeneratorOutput::StandardTracks::kPose)];
						if (oPoseHdr.numData > 0 && oPoseHdr.elementSizeBytes == sizeof(RE::hkQsTransform)) {
							auto*             obase = reinterpret_cast<std::uint8_t*>(other->tracks);
							const std::size_t m = std::min<std::size_t>(n, static_cast<std::size_t>(oPoseHdr.numData));
							std::memcpy(obase + oPoseHdr.dataOffset, posePtr, m * sizeof(RE::hkQsTransform));
							if (oWfmHdr.numData > 0 && oWfmHdr.elementSizeBytes == sizeof(RE::hkQsTransform)) {
								std::memcpy(obase + oWfmHdr.dataOffset, curWfmPtr, sizeof(RE::hkQsTransform));
							}
						}
					}
				}
			}
		}

		void BlendActivateHook(RE::hkbBlendingTransitionEffect* a_self, const RE::hkbContext& a_ctx)
		{
			g_origBlendActivate(a_self, a_ctx);
			RE::KNOCK_STATE_ENUM ks{};
			auto*                actor = KnockedActor(a_ctx, ks, false);
			if (!actor || !a_self || a_self->fromGenerator == a_self->toGenerator) {
				return;
			}
			if (ks != RE::KNOCK_STATE_ENUM::kQueued && ks != RE::KNOCK_STATE_ENUM::kGetUp) {
				return;
			}
			a_self->blendCurve = 0;  // BLEND_CURVE_SMOOTH (3t^2 - 2t^3)
		}

		void ClipActivateHook(RE::hkbClipGenerator* a_self, const RE::hkbContext& a_ctx)
		{
			g_origClipActivate(a_self, a_ctx);
			if (!a_self || !a_self->binding || !a_self->binding->animation || !a_self->animationControl) {
				return;
			}
			const char* name = a_self->animationName.c_str();
			if (!ContainsCI(name, "getup")) {
				return;
			}
			RE::KNOCK_STATE_ENUM ks{};
			auto*                actor = KnockedActor(a_ctx, ks, true);
			if (!actor) {
				return;
			}
			const float dur = a_self->binding->animation->duration;
			if (dur <= 0.4f) {
				return;
			}
			bool inGetUp = false;
			bool tracked = false;
			{
				std::scoped_lock l(g_getUpLock);
				const auto       bit = g_getUpBlends.find(a_ctx.character);
				const bool       hasBlend = bit != g_getUpBlends.end();
				if (ks == RE::KNOCK_STATE_ENUM::kNormal && !hasBlend) {
					return;
				}
				inGetUp = hasBlend && bit->second.inGetUp;
				auto& vec = g_getUpClips[a_ctx.character];
				if (std::ranges::find(vec, a_self) == vec.end()) {
					vec.push_back(a_self);
				}
				tracked = true;
			}
			// If hkbGetUpModifier::Activate already ran before its child hkbClipGenerator::Activate, advance the clip
			// past its static flat T-pose intro here so Frame 0 never starts in the flat pose.
			if (tracked && inGetUp && dur > 0.6f && a_self->localTime < 0.15f) {
				const float skip = std::clamp(dur * 0.16f, 0.22f, 0.34f);
				const float speed = std::max(a_self->playbackSpeed, 0.25f);
				g_origClipUpdate(a_self, a_ctx, skip / speed);
			}
			logger::info("{:08X}: get-up clip '{}' tracked (knock {}, dur {:.2f} s, localTime {:.2f} s)",
				actor->GetFormID(), name, static_cast<int>(ks), dur, a_self->localTime);
		}

		void ClipDeactivateHook(RE::hkbClipGenerator* a_self, const RE::hkbContext& a_ctx)
		{
			if (a_self && a_ctx.character) {
				const char* name = a_self->animationName.c_str();
				if (ContainsCI(name, "getup")) {
					std::scoped_lock l(g_getUpLock);
					if (const auto it = g_getUpClips.find(a_ctx.character); it != g_getUpClips.end()) {
						std::erase(it->second, a_self);
						if (it->second.empty()) {
							g_getUpClips.erase(it);
						}
					}
				}
			}
			g_origClipDeactivate(a_self, a_ctx);
		}

		void ClipUpdateHook(RE::hkbClipGenerator* a_self, const RE::hkbContext& a_ctx, float a_dt)
		{
			g_origClipUpdate(a_self, a_ctx, a_dt);
		}
	}

	void HookGetUp()
	{
		g_bsGraphVt = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BShkbAnimationGraph[0] }.address();
		logger::info("BShkbAnimationGraph vtable {:X}", g_bsGraphVt);

		auto hookSlot = [](std::uintptr_t*& a_slot, auto& a_orig, std::uintptr_t a_vt, std::size_t a_idx, auto a_fn, const char* a_name) {
			if (a_slot) {
				return;
			}
			a_slot = reinterpret_cast<std::uintptr_t*>(a_vt) + a_idx;
			a_orig = reinterpret_cast<std::remove_reference_t<decltype(a_orig)>>(*a_slot);
			PatchSlot(a_slot, reinterpret_cast<std::uintptr_t>(a_fn));
			logger::info("hooked {} (vtable {:X}[{}], was {:X})", a_name, a_vt, a_idx, reinterpret_cast<std::uintptr_t>(a_orig));
		};

		const auto vtBlend = REL::Relocation<std::uintptr_t>{ RE::VTABLE_hkbBlendingTransitionEffect[0] }.address();
		const auto vtClip = REL::Relocation<std::uintptr_t>{ RE::VTABLE_hkbClipGenerator[0] }.address();
		const auto vtTimer = REL::Relocation<std::uintptr_t>{ RE::VTABLE_hkbTimerModifier[0] }.address();
		const auto vtPowered = REL::Relocation<std::uintptr_t>{ RE::VTABLE_hkbPoweredRagdollControlsModifier[0] }.address();
		const auto vtGetUp = REL::Relocation<std::uintptr_t>{ RE::VTABLE_hkbGetUpModifier[0] }.address();

		hookSlot(g_blendSlot, g_origBlendActivate, vtBlend, 4, &BlendActivateHook, "hkbBlendingTransitionEffect::Activate");
		hookSlot(g_clipActSlot, g_origClipActivate, vtClip, 4, &ClipActivateHook, "hkbClipGenerator::Activate");
		hookSlot(g_clipUpdSlot, g_origClipUpdate, vtClip, 5, &ClipUpdateHook, "hkbClipGenerator::Update");
		hookSlot(g_clipDeactSlot, g_origClipDeactivate, vtClip, 7, &ClipDeactivateHook, "hkbClipGenerator::Deactivate");
		hookSlot(g_timerActSlot, g_origTimerActivate, vtTimer, 4, &TimerActivateHook, "hkbTimerModifier::Activate");
		hookSlot(g_poweredSlot, g_origPoweredModify, vtPowered, 23, &PoweredModifyHook, "hkbPoweredRagdollControlsModifier::Modify");
		hookSlot(g_getUpActSlot, g_origGetUpActivate, vtGetUp, 4, &GetUpActivateHook, "hkbGetUpModifier::Activate");
		hookSlot(g_getUpModSlot, g_origGetUpModify, vtGetUp, 23, &GetUpModifyHook, "hkbGetUpModifier::Modify");
	}

	void UnhookGetUp()
	{
		auto restore = [](std::uintptr_t*& a_slot, std::uintptr_t a_hook, std::uintptr_t a_orig, const char* a_name) {
			if (!a_slot) {
				return;
			}
			if (*a_slot == a_hook) {
				PatchSlot(a_slot, a_orig);
			} else {
				HMODULE self{};
				GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(a_hook), &self);
				logger::warn("{} hooked over ours by another mod: this core stays loaded", a_name);
			}
			a_slot = nullptr;
		};
		restore(g_blendSlot, reinterpret_cast<std::uintptr_t>(&BlendActivateHook), reinterpret_cast<std::uintptr_t>(g_origBlendActivate),
			"hkbBlendingTransitionEffect::Activate");
		restore(g_clipActSlot, reinterpret_cast<std::uintptr_t>(&ClipActivateHook), reinterpret_cast<std::uintptr_t>(g_origClipActivate),
			"hkbClipGenerator::Activate");
		restore(g_clipUpdSlot, reinterpret_cast<std::uintptr_t>(&ClipUpdateHook), reinterpret_cast<std::uintptr_t>(g_origClipUpdate),
			"hkbClipGenerator::Update");
		restore(g_clipDeactSlot, reinterpret_cast<std::uintptr_t>(&ClipDeactivateHook), reinterpret_cast<std::uintptr_t>(g_origClipDeactivate),
			"hkbClipGenerator::Deactivate");
		restore(g_timerActSlot, reinterpret_cast<std::uintptr_t>(&TimerActivateHook), reinterpret_cast<std::uintptr_t>(g_origTimerActivate),
			"hkbTimerModifier::Activate");
		restore(g_poweredSlot, reinterpret_cast<std::uintptr_t>(&PoweredModifyHook), reinterpret_cast<std::uintptr_t>(g_origPoweredModify),
			"hkbPoweredRagdollControlsModifier::Modify");
		restore(g_getUpActSlot, reinterpret_cast<std::uintptr_t>(&GetUpActivateHook), reinterpret_cast<std::uintptr_t>(g_origGetUpActivate),
			"hkbGetUpModifier::Activate");
		restore(g_getUpModSlot, reinterpret_cast<std::uintptr_t>(&GetUpModifyHook), reinterpret_cast<std::uintptr_t>(g_origGetUpModify),
			"hkbGetUpModifier::Modify");
		std::vector<std::pair<RE::ActorHandle, std::uint8_t>> toRestore;
		{
			std::scoped_lock l(g_getUpLock);
			for (const auto& [ch, b] : g_getUpBlends) {
				if (b.forcedFullRate) {
					toRestore.emplace_back(b.actorHandle, b.savedUnk248);
				}
			}
			g_getUpBlends.clear();
			g_getUpClips.clear();
		}
		for (const auto& [h, saved] : toRestore) {
			RestoreFullRateByHandle(h, saved);
		}
	}
}
