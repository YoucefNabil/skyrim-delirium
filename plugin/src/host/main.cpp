#include "core_api.h"
#pragma warning(push)
#pragma warning(disable : 4099 5054)  // the framework's own header
#include "third_party/SKSEMenuFramework.h"
#pragma warning(pop)

#include <fstream>
#include <thread>

namespace
{
	// ---- the core (SkyrimDeliriumCore.dll): loaded from a temporary copy so it can be rebuilt and swapped in game.
	// Hooks reach it through Use, which holds a shared lock; a reload takes it exclusively, so no hook is inside the
	// old core while it shuts down. Nested hooks on one thread (Skyrim calling a hooked function from inside the
	// core) don't lock again.
	namespace core
	{
		SRWLOCK                          lock = SRWLOCK_INIT;
		const delirium::CoreApi*         api = nullptr;
		HMODULE                          mod = nullptr;
		thread_local int                 depth = 0;
		std::filesystem::path            pluginDir;
		bool                             dataLoaded = false;
		int                              generation = 0;

		struct Use
		{
			const delirium::CoreApi* c;
			bool                     locked;
			Use() : locked(depth++ == 0)
			{
				if (locked) {
					AcquireSRWLockShared(&lock);
				}
				c = api;
			}
			~Use()
			{
				if (locked) {
					ReleaseSRWLockShared(&lock);
				}
				--depth;
			}
			Use(const Use&) = delete;
			Use&                     operator=(const Use&) = delete;
			explicit                 operator bool() const { return c != nullptr; }
			const delirium::CoreApi* operator->() const { return c; }
		};

		bool Load()
		{
			const auto      source = pluginDir / L"SkyrimDelirium" / L"SkyrimDeliriumCore.dll";
			wchar_t         tmp[MAX_PATH]{};
			GetTempPathW(MAX_PATH, tmp);
			const auto      dir = std::filesystem::path(tmp) / L"SkyrimDelirium";
			std::error_code ec;
			std::filesystem::create_directories(dir, ec);
			for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
				std::filesystem::remove_all(e.path(), ec);  // old copies (the loaded one stays: it is locked)
			}
			// one folder per load, with the PDB beside it, so a debugger's lock on the last copy never blocks the next
			const auto folder = dir / std::format(L"{}_{}", GetCurrentProcessId(), ++generation);
			std::filesystem::create_directories(folder, ec);
			const auto copy = folder / L"SkyrimDeliriumCore.dll";
			if (!CopyFileW(source.c_str(), copy.c_str(), FALSE)) {
				logger::error("core: can't copy {} (error {})", source.string(), GetLastError());
				return false;
			}
			auto pdb = source;
			CopyFileW(pdb.replace_extension(L".pdb").c_str(), (folder / L"SkyrimDeliriumCore.pdb").c_str(), FALSE);
			const HMODULE m = LoadLibraryW(copy.c_str());
			const auto    get = m ? reinterpret_cast<delirium::GetCoreApi>(GetProcAddress(m, "DeliriumCore_Get")) : nullptr;
			const auto*   a = get ? get() : nullptr;
			if (!a || a->version != delirium::kCoreApi) {
				logger::error("core: {} is not a core for this host (error {}, api {})", copy.string(), GetLastError(), a ? a->version : 0);
				if (m) {
					FreeLibrary(m);
				}
				return false;
			}
			if (!a->init(SKSE::GetTaskInterface(), pluginDir.c_str(), dataLoaded)) {
				logger::error("core: not started (see SkyrimDeliriumCore.log)");
			}
			AcquireSRWLockExclusive(&lock);
			api = a;
			mod = m;
			ReleaseSRWLockExclusive(&lock);
			logger::info("core {} loaded", generation);
			return true;
		}

		// main thread. The old core lets go of every NPC, then is freed two task rounds later: tasks it queued
		// itself run first.
		void Reload()
		{
			AcquireSRWLockExclusive(&lock);
			const auto* old = api;
			const auto  oldMod = mod;
			api = nullptr;
			mod = nullptr;
			ReleaseSRWLockExclusive(&lock);
			if (old) {
				old->shutdown();
			}
			logger::info("core: reloading");
			SKSE::GetTaskInterface()->AddTask([oldMod]() {
				SKSE::GetTaskInterface()->AddTask([oldMod]() {
					if (oldMod) {
						FreeLibrary(oldMod);
					}
					Load();
				});
			});
		}

		// Data/../My Games/.../SKSE/SkyrimDelirium.cmd: lines for the core (see Engine::Command), or "reload".
		// Tools write it under another name and rename it, so it is never read half written.
		// also SkyrimDelirium.ini: edited while the game runs, the core reads it again (its own saves it skips)
		void Watch()
		{
			const auto                      path = *SKSE::log::log_directory() / "SkyrimDelirium.cmd";
			const std::filesystem::path     ini = "Data/SKSE/Plugins/SkyrimDelirium.ini";
			std::error_code                 iec;
			std::filesystem::file_time_type iniTime = std::filesystem::last_write_time(ini, iec);
			for (unsigned tick = 0;; ++tick) {
				Sleep(100);
				if (tick % 5 == 0) {
					if (const auto t = std::filesystem::last_write_time(ini, iec); !iec && t != iniTime) {
						iniTime = t;
						SKSE::GetTaskInterface()->AddTask([]() {
							if (Use u; u) {
								u->settingsFileChanged();
							}
						});
					}
				}
				std::vector<std::string> lines;
				{
					std::ifstream in(path);
					if (!in) {
						continue;
					}
					for (std::string l; std::getline(in, l);) {
						while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) {
							l.pop_back();
						}
						if (!l.empty()) {
							lines.push_back(l);
						}
					}
				}
				std::error_code ec;
				std::filesystem::remove(path, ec);
				SKSE::GetTaskInterface()->AddTask([lines]() {
					for (const auto& l : lines) {
						if (l == "reload") {
							Reload();
							return;  // the rest waits for the next file: the new core isn't loaded yet
						}
						Use u;
						if (u) {
							u->command(l.c_str());
						}
					}
				});
			}
		}
	}

	// NPC animation runs in per-actor jobs (RunOneActorAnimationUpdateJob, AE id 41453) that call
	// Actor::UpdateAnimationInternal directly, not through the vtable. We hook that call: Skyrim poses the
	// actor, then Delirium steps and overwrites the bones it drives. (The vtable slot 0x7D is never called for NPCs.)
	struct UpdateAnimationInternal
	{
		static void thunk(RE::Actor* a_this, float a_delta)
		{
			func(a_this, a_delta);
			// on SE 1.5.97 the same update is also called for any animated reference (fish, movable statics)
			if (!a_this || !a_this->Is(RE::FormType::ActorCharacter)) {
				return;
			}
			calls.fetch_add(1, std::memory_order_relaxed);
			if (core::Use c; c) {
				c->afterAnimation(a_this, a_delta);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
		static inline std::atomic<std::uint64_t>      calls{ 0 };
		static inline bool                             installed{ false };

		static void Install()
		{
			constexpr std::size_t           kOffset = 0x74;
			REL::Relocation<std::uintptr_t> job{ REL::RelocationID(40436, 41453) };
			const auto                      site = job.address() + kOffset;
			const auto                      base = REL::Module::get().base();
			const auto*                     op = reinterpret_cast<const std::uint8_t*>(site);
			if (*op != 0xE8) {
				logger::error("animation hook: +{:X} is not a call (byte {:02X}); not hooked", site - base, *op);
				return;
			}
			const auto target = site + 5 + *reinterpret_cast<const std::int32_t*>(site + 1);
			func = SKSE::GetTrampoline().write_call<5>(site, thunk);
			installed = true;
			logger::info("animation hook at +{:X} (calls +{:X})", site - base, target - base);
			// every other call to the same update: a path we don't hook would show the plain animation on its frames
			const auto text = REL::Module::get().segment(REL::Segment::textx);
			const auto* b = reinterpret_cast<const std::uint8_t*>(text.address());
			int         more = 0;
			for (std::size_t i = 0; i + 5 <= text.size(); ++i) {
				if (b[i] != 0xE8 && b[i] != 0xE9) {
					continue;
				}
				const auto at = text.address() + i;
				if (at == site || at + 5 + *reinterpret_cast<const std::int32_t*>(b + i + 1) != target) {
					continue;
				}
				++more;
				if (b[i] == 0xE8) {
					SKSE::GetTrampoline().write_call<5>(at, thunk);
					logger::info("animation hook: also hooked the call at +{:X}", at - base);
				} else {
					logger::info("animation hook: jump to it at +{:X} (not hooked)", at - base);
				}
			}
			logger::info("animation hook: {} other call sites", more);
		}
	};

	// Skyrim's per-bone copy of the animation graph's pose into the skeleton nodes (AE id 63856). Two callers:
	// the normal graph update (id 63568) and the post-physics one used while ragdolled (id 63563). Nothing else
	// writes the bone locals, so Delirium's bones go on right after every copy and the plain pose is never drawn.
	struct PoseToNodes
	{
		static void Run(const void* a_poseLocal, void* a_boneNodes, std::uint16_t a_count, bool a_postPhysics)
		{
			func(a_poseLocal, a_boneNodes, a_count);
			if (core::Use c; c && c->busy()) {
				// a_boneNodes is BShkbAnimationGraph::boneNodes (0x160); the graph's holder (0x210) is the actor
				auto* graph = reinterpret_cast<RE::BShkbAnimationGraph*>(static_cast<std::uint8_t*>(a_boneNodes) - 0x160);
				if (graph->holder) {
					c->afterPose(graph->holder, a_postPhysics);
				}
			}
		}
		static void thunk(const void* a_p, void* a_n, std::uint16_t a_c) { Run(a_p, a_n, a_c, false); }
		static void thunkPost(const void* a_p, void* a_n, std::uint16_t a_c) { Run(a_p, a_n, a_c, true); }
		static inline REL::Relocation<decltype(thunk)> func;

		static void Install()
		{
			const auto base = REL::Module::get().base();
			const auto copy = REL::Relocation<std::uintptr_t>{ REL::RelocationID(62933, 63856) }.address();
			const std::tuple<REL::RelocationID, std::size_t, void (*)(const void*, void*, std::uint16_t)> sites[]{
				{ REL::RelocationID(62627, 63568), REL::Relocate<std::size_t>(0x7BF, 0x382), &thunk },
				{ REL::RelocationID(62622, 63563), REL::Relocate<std::size_t>(0x287, 0x285), &thunkPost }
			};
			std::array<std::uintptr_t, 2> known{};
			std::size_t                   k = 0;
			for (const auto& [id, off, fn] : sites) {
				const auto  site = REL::Relocation<std::uintptr_t>{ id }.address() + off;
				known[k++] = site;
				const auto* op = reinterpret_cast<const std::uint8_t*>(site);
				if (*op != 0xE8 || site + 5 + *reinterpret_cast<const std::int32_t*>(site + 1) != copy) {
					logger::error("pose hook: +{:X} is not the call to the bone copy +{:X}; not hooked", site - base, copy - base);
					continue;
				}
				func = SKSE::GetTrampoline().write_call<5>(site, fn);
				logger::info("pose hook at +{:X}", site - base);
			}
			// other calls to the same bone copy (notably the distance-LOD animation graph path, AE +0xBB2B01):
			// without hooking them, distant NPCs overwrite their bones with Skyrim's LOD pose on alternate frames
			const auto  text = REL::Module::get().segment(REL::Segment::textx);
			const auto* b = reinterpret_cast<const std::uint8_t*>(text.address());
			int         extra = 0;
			for (std::size_t i = 0; i + 5 <= text.size(); ++i) {
				if (b[i] != 0xE8) {
					continue;
				}
				const auto at = text.address() + i;
				if (at == known[0] || at == known[1] || at + 5 + *reinterpret_cast<const std::int32_t*>(b + i + 1) != copy) {
					continue;
				}
				const auto prev = SKSE::GetTrampoline().write_call<5>(at, &thunk);
				if (!func.address()) {
					func = prev;
				}
				++extra;
				logger::info("pose hook: also hooked call at +{:X}", at - base);
			}
			logger::info("pose hook: {} other call site(s)", extra);
		}
	};

	// Skyrim's ragdoll driver update (AE id 63562) ends in one of two calls, both (driver, dt, context, output pose):
	// - +0x256 hkbRagdollDriver::driveToPose, while the behaviour output has ragdoll controls on (AE 63776);
	// - +0x1AE the passive update (AE 58292), which only reads the pose back from the bodies. A death turns the controls
	//   off ~0.4 s in, so a corpse dying on her feet or writhing after unpin only ever goes through this one.
	// While Delirium owns a ragdolled NPC we steer Skyrim's bodies onto Delirium's pose around either call, so Skyrim's
	// own ragdoll (and with it the actor's position, crosshair, hits and get-up) follows our body. Missing the passive
	// call left corpses unsteered while their meshes drew Delirium's pose: limbs stretched, then a snap at unpin.
	// Precision hooks the driveToPose call; write_call chains through it.
	struct DriveToPose
	{
		using Fn = void(RE::hkbRagdollDriver*, float, const void*, void*);

		static void Drive(Fn* a_func, RE::hkbRagdollDriver* a_driver, float a_dt, const void* a_context, void* a_output)
		{
			core::Use c;
			if (c && c->busy() && a_driver && a_driver->character && a_driver->character->behaviorGraph) {
				if (auto* graph = reinterpret_cast<RE::BShkbAnimationGraph*>(a_driver->character->behaviorGraph->userData); graph && graph->holder) {
					auto* holder = graph->holder;
					c->driveRagdoll(holder, a_driver, a_dt, false);
					a_func(a_driver, a_dt, a_context, a_output);
					// Skyrim's driver may set its own velocities: ours go back on top
					c->driveRagdoll(holder, a_driver, a_dt, true);
					return;
				}
			}
			a_func(a_driver, a_dt, a_context, a_output);
		}

		static void thunk(RE::hkbRagdollDriver* a_d, float a_dt, const void* a_c, void* a_o) { Drive(func.get(), a_d, a_dt, a_c, a_o); }
		static void thunkPassive(RE::hkbRagdollDriver* a_d, float a_dt, const void* a_c, void* a_o) { Drive(passive.get(), a_d, a_dt, a_c, a_o); }
		static inline REL::Relocation<Fn> func;
		static inline REL::Relocation<Fn> passive;

		static void Install()
		{
			const auto base = REL::Module::get().base();
			const auto update = REL::Relocation<std::uintptr_t>{ REL::RelocationID(62621, 63562) }.address();
			const auto site = update + REL::Relocate<std::size_t>(0x25B, 0x256);
			if (*reinterpret_cast<const std::uint8_t*>(site) != 0xE8) {
				logger::error("ragdoll hook: +{:X} is not a call; not hooked", site - base);
				return;
			}
			func = SKSE::GetTrampoline().write_call<5>(site, thunk);
			logger::info("ragdoll hook at +{:X} (was calling +{:X})", site - base, func.address() - base);

			// the passive call: read in 1.5.97's code (SE id 57724 at +0x1B3) and 1.6.1170's (AE 58292 at +0x1AE, the same in
			// 1.7.104); both start by returning when the driver has no ragdoll instance (+0x88) or it is off (+0xC6)
			const auto other = update + REL::Relocate<std::size_t>(0x1B3, 0x1AE);
			const auto want = REL::Relocation<std::uintptr_t>{ REL::RelocationID(57724, 58292) }.address();
			if (*reinterpret_cast<const std::uint8_t*>(other) != 0xE8 ||
				other + 5 + *reinterpret_cast<const std::int32_t*>(other + 1) != want) {
				logger::error("passive ragdoll hook: +{:X} is not the call to +{:X}; not hooked", other - base, want - base);
				return;
			}
			passive = SKSE::GetTrampoline().write_call<5>(other, thunkPassive);
			logger::info("passive ragdoll hook at +{:X} (was calling +{:X})", other - base, passive.address() - base);
		}
	};

	// The frame's sync point (call at AE id 36564 + 0x9DC, 0x9EE from 1.7.99; SE 35565 + 0x56D): SMP (FSMP, HDT-SMP)
	// hooks this call and writes its bones' world transforms after it, before the frame is drawn. Ours goes on top at
	// kDataLoaded, after theirs (kPostPostLoad), so it runs after their write: the core puts what they wrote into her
	// drawn pose there (body/show.cpp). write_call chains through theirs.
	struct FrameSync
	{
		static void thunk(void* a_this)
		{
			func(a_this);
			if (core::Use c; c && c->busy()) {
				c->frameSync();
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;

		static void Install()
		{
			const auto base = REL::Module::get().base();
			const auto at = REL::Module::IsAE() && REL::Module::get().version() >= SKSE::RUNTIME_SSE_1_7_99 ? 0x9EE : 0x9DC;
			const auto site = REL::Relocation<std::uintptr_t>{ REL::RelocationID(35565, 36564) }.address() + REL::Relocate<std::size_t>(0x56D, at);
			if (*reinterpret_cast<const std::uint8_t*>(site) != 0xE8) {
				logger::error("frame sync hook: +{:X} is not a call; not hooked (SMP cloth stays still while Delirium poses)", site - base);
				return;
			}
			func = SKSE::GetTrampoline().write_call<5>(site, thunk);
			logger::info("frame sync hook at +{:X} (was calling +{:X})", site - base, func.address() - base);
		}
	};

	// Skyrim's knock-state update (AE 39896) asks Actor::IsRagdollMovingSlowEnoughToGetUp (AE 37689) whether a
	// knocked-down actor may get up. While Delirium still moves the body the answer is no; once it has settled
	// Skyrim's own check decides and its vanilla get-up starts from our pose.
	struct GetUpCheck
	{
		static bool thunk(RE::Actor* a_actor)
		{
			if (core::Use c; c && c->busy() && a_actor && c->keepsDown(a_actor)) {
				return false;
			}
			return func(a_actor);
		}
		static inline REL::Relocation<decltype(thunk)> func;

		static void Install()
		{
			const auto base = REL::Module::get().base();
			const auto site = REL::Relocation<std::uintptr_t>{ REL::RelocationID(38859, 39896) }.address() + REL::Relocate<std::size_t>(0x3DB, 0x2B6);
			const auto want = REL::Relocation<std::uintptr_t>{ REL::RelocationID(36681, 37689) }.address();
			const auto* p = reinterpret_cast<const std::uint8_t*>(site);
			if (p[0] != 0xE8 || site + 5 + *reinterpret_cast<const std::int32_t*>(p + 1) != want) {
				logger::error("get-up hook: +{:X} is not the call to IsRagdollMovingSlowEnoughToGetUp; not hooked", site - base);
				return;
			}
			func = SKSE::GetTrampoline().write_call<5>(site, thunk);
			logger::info("get-up hook at +{:X}", site - base);
		}
	};

	// A hook at a function's first bytes, for functions with many callers: its opening instructions (a_expect, whole
	// instructions with nothing position dependent) are copied into the trampoline followed by a jump back past them,
	// and the function's start jumps to a_thunk. A start that is already a jump (another mod hooked it first) is
	// chained instead. Returns what calls the original, 0 if the bytes were not what we know (nothing is patched).
	std::uintptr_t HookEntry(std::uintptr_t a_fn, std::span<const std::uint8_t> a_expect, void* a_thunk, const char* a_name)
	{
		const auto  base = REL::Module::get().base();
		const auto* p = reinterpret_cast<const std::uint8_t*>(a_fn);
		auto&       t = SKSE::GetTrampoline();
		auto        absJump = [](std::uint8_t* at, std::uintptr_t to) {
			const std::uint8_t op[6]{ 0xFF, 0x25, 0, 0, 0, 0 };  // jmp [rip+0]
			std::memcpy(at, op, 6);
			std::memcpy(at + 6, &to, 8);
		};
		std::uintptr_t orig = 0;
		if (p[0] == 0xE9) {
			const auto target = a_fn + 5 + *reinterpret_cast<const std::int32_t*>(p + 1);
			auto*      stub = static_cast<std::uint8_t*>(t.allocate(14));
			absJump(stub, target);
			orig = reinterpret_cast<std::uintptr_t>(stub);
			logger::info("{} hook: +{:X} already jumps to +{:X} (another mod): chained", a_name, a_fn - base, target - base);
		} else if (std::memcmp(p, a_expect.data(), a_expect.size()) == 0) {
			auto* stub = static_cast<std::uint8_t*>(t.allocate(a_expect.size() + 14));
			std::memcpy(stub, a_expect.data(), a_expect.size());
			absJump(stub + a_expect.size(), a_fn + a_expect.size());
			orig = reinterpret_cast<std::uintptr_t>(stub);
		} else {
			logger::error("{} hook: +{:X} starts with unknown bytes ({:02X} {:02X} {:02X} {:02X}); not hooked", a_name, a_fn - base, p[0], p[1], p[2], p[3]);
			return 0;
		}
		t.write_branch<5>(a_fn, reinterpret_cast<std::uintptr_t>(a_thunk));
		logger::info("{} hook at +{:X}", a_name, a_fn - base);
		return orig;
	}

	// Actor::ProcessHitData (AE 38586): every weapon hit an actor takes (melee, arrows, bashes, explosions) with its
	// HitData. The core records it first (point, direction, damage, attacker): Skyrim's stagger is called from inside.
	struct ProcessHitData
	{
		static std::uintptr_t thunk(RE::Actor* a_target, RE::HitData* a_hit)
		{
			const bool wasDead = a_target && a_target->IsDead();
			if (core::Use c; c && a_target && a_hit) {
				c->onHitData(a_target, a_hit, false, false);
			}
			const auto r = func(a_target, a_hit);  // whatever it returns passes through
			if (core::Use c; c && a_target && a_hit) {
				c->onHitData(a_target, a_hit, true, !wasDead && a_target->IsDead());
			}
			return r;
		}
		static inline std::uintptr_t (*func)(RE::Actor*, RE::HitData*){};

		static void Install()
		{
			// mov rax, rsp; push rbp; push rsi
			static constexpr std::uint8_t kStart[]{ 0x48, 0x8B, 0xC4, 0x55, 0x56 };
			func = reinterpret_cast<decltype(func)>(
				HookEntry(REL::Relocation<std::uintptr_t>{ REL::RelocationID(37633, 38586) }.address(), kStart, reinterpret_cast<void*>(&thunk), "hit"));
		}
	};

	// The actor's stagger (AE 37710; the hit's stagger, Fus, magic stagger effects, area staggers, a knock that can't
	// ragdoll): Skyrim's runs as always (it stops what she was doing), Delirium then plays it on the body.
	struct Stagger
	{
		static bool thunk(RE::Actor* a_target, float a_magnitude, RE::Actor* a_source)
		{
			bool probed = false;
			if (core::Use c; c && a_target) {
				probed = c->beginStagger(a_target);
			}
			const bool was = !probed && a_target && a_target->AsActorState()->IsStaggered();
			const bool r = func(a_target, a_magnitude, a_source);
			if (core::Use c; c && a_target) {
				c->onStagger(a_target, a_magnitude, a_source, !was && a_target->AsActorState()->IsStaggered(), probed);
			}
			return r;
		}
		static inline bool (*func)(RE::Actor*, float, RE::Actor*){};

		static void Install()
		{
			// AE: mov rax, rsp; push rdi; sub rsp, 0C0h. SE: mov rax, rsp; push rbp; push rsi; push rdi
			static constexpr std::uint8_t kStartAE[]{ 0x48, 0x8B, 0xC4, 0x57, 0x48, 0x81, 0xEC, 0xC0, 0x00, 0x00, 0x00 };
			static constexpr std::uint8_t kStartSE[]{ 0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57 };
			const auto kStart = REL::Module::IsAE() ? std::span<const std::uint8_t>(kStartAE) : std::span<const std::uint8_t>(kStartSE);
			func = reinterpret_cast<decltype(func)>(
				HookEntry(REL::Relocation<std::uintptr_t>{ REL::RelocationID(36700, 37710) }.address(), kStart, reinterpret_cast<void*>(&thunk), "stagger"));
		}
	};

	// The actor's bump reaction (AE 37409, SE 36415; called by the bump handler, its delayed small bump and one more):
	// Skyrim puts her on a package to get out of the way and says a line; a big bump (the bumper sprinting or fast)
	// also plays ActionBumpedInto, its baked stumble. Nothing else plays that action. When the core takes a big bump,
	// Skyrim's runs as a small one (the package and the line, no stumble) and Delirium plays it on the body.
	struct Bump
	{
		static void thunk(RE::Actor* a_this, RE::Actor* a_bumper, bool a_big, bool a_silent)
		{
			if (a_big && a_this) {
				if (core::Use c; c && c->onBump(a_this, a_bumper)) {
					a_big = false;
				}
			}
			func(a_this, a_bumper, a_big, a_silent);
		}
		static inline void (*func)(RE::Actor*, RE::Actor*, bool, bool){};

		static void Install()
		{
			// mov rax, rsp; push rdi; push r12 (SE and AE)
			static constexpr std::uint8_t kStart[]{ 0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54 };
			func = reinterpret_cast<decltype(func)>(
				HookEntry(REL::Relocation<std::uintptr_t>{ REL::RelocationID(36415, 37409) }.address(), kStart, reinterpret_cast<void*>(&thunk), "bump"));
		}
	};

	// An NPC's death (Character::KillImpl, vtable 0x10E; the player's is PlayerCharacter's, not hooked): the core may
	// hold it back a few seconds, so she dies on her feet in Delirium first, then calls it again itself
	struct Kill
	{
		static void thunk(RE::Actor* a_this, RE::Actor* a_attacker, float a_damage, bool a_sendEvent, bool a_ragdollInstant)
		{
			if (core::Use c; c && a_this && c->onKill(a_this, a_attacker, a_damage, a_sendEvent, a_ragdollInstant)) {
				return;
			}
			func(a_this, a_attacker, a_damage, a_sendEvent, a_ragdollInstant);
		}
		static inline REL::Relocation<decltype(thunk)> func;

		static void Install()
		{
			REL::Relocation<std::uintptr_t> vt{ RE::VTABLE_Character[0] };
			func = vt.write_vfunc(0x10E, thunk);
			logger::info("kill hook on Character's vtable (slot 10E)");
		}
	};

	class KeySink : public RE::BSTEventSink<RE::InputEvent*>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_events, RE::BSTEventSource<RE::InputEvent*>*) override
		{
			if (!a_events || RE::UI::GetSingleton()->GameIsPaused()) {
				return RE::BSEventNotifyControl::kContinue;
			}
			for (auto* e = *a_events; e; e = e->next) {
				if (e->GetEventType() != RE::INPUT_EVENT_TYPE::kButton || e->GetDevice() != RE::INPUT_DEVICE::kKeyboard) {
					continue;
				}
				if (auto* b = e->AsButtonEvent(); b && b->IsDown()) {
					if (const auto key = b->GetIDCode(); key == 0x41 || key == 0x42) {
						logger::info("animation hook calls so far: {}{}", UpdateAnimationInternal::calls.load(),
							UpdateAnimationInternal::installed ? "" : " (hook not installed)");
					}
					if (core::Use c; c) {
						c->onKey(b->GetIDCode());
					}
				}
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	// ---- the in-game menu (SKSE Menu Framework, when installed: F1, Mod Control Panel, Skyrim Delirium). The core draws
	// the pages, so they change with a hot reload; these callbacks stay registered and point into the host.
	namespace menu
	{
		template <int P>
		void __stdcall Page()
		{
			if (core::Use c; c) {
				c->menu(P);
			} else {
				ImGuiMCP::TextUnformatted("Skyrim Delirium's core is not loaded (see SkyrimDelirium.log).");
			}
		}

		void Register()
		{
			if (!GetModuleHandleW(L"SKSEMenuFramework")) {
				logger::info("menu: SKSE Menu Framework not installed (the settings are in SkyrimDelirium.ini)");
				return;
			}
			// the page numbers are Engine::Menu's
			SKSEMenuFramework::SetSection("Skyrim Delirium");
			SKSEMenuFramework::AddSectionItem("Quick", Page<7>);
			SKSEMenuFramework::AddSectionItem("Reactions", Page<0>);
			SKSEMenuFramework::AddSectionItem("Strength", Page<1>);
			SKSEMenuFramework::AddSectionItem("Difficulty", Page<2>);
			SKSEMenuFramework::AddSectionItem("Timing", Page<3>);
			SKSEMenuFramework::AddSectionItem("Advanced", Page<4>);
			SKSEMenuFramework::AddSectionItem("Presets", Page<5>);
			SKSEMenuFramework::AddSectionItem("Help", Page<6>);
			logger::info("menu: in SKSE Menu Framework, section Skyrim Delirium");
		}
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kPostLoad:
			menu::Register();
			break;
		case SKSE::MessagingInterface::kDataLoaded:
			{
				FrameSync::Install();
				core::dataLoaded = true;
				if (core::Use c; c) {
					c->dataLoaded();
				}
				static KeySink keys;
				RE::BSInputDeviceManager::GetSingleton()->AddEventSink<RE::InputEvent*>(&keys);
				std::thread(core::Watch).detach();
				logger::info("input and command file installed");
			}
			break;
		default:
			break;
		}
	}
}

SKSEPluginInfo(
	.Version = REL::Version{ 3, 0, 0, 0 },
	.Name = "SkyrimDelirium"sv,
	.Author = "Youcef"sv,
	.RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary)

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse, { .trampoline = false });
	logger::info("SkyrimDelirium {} loaded", DELIRIUM_VERSION);
	{
		HMODULE m{};
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&core::Load), &m);
		wchar_t p[MAX_PATH]{};
		GetModuleFileNameW(m, p, MAX_PATH);
		core::pluginDir = std::filesystem::path(p).parent_path();
	}
	core::Load();
	// CommonLib allocates the trampoline once (later requests are ignored): room for every hook (14 bytes each, the
	// animation hook's extra call sites too) and the entry hooks' copied openings
	SKSE::AllocTrampoline(1024);
	UpdateAnimationInternal::Install();  // does nothing per frame until a body is active
	PoseToNodes::Install();
	DriveToPose::Install();
	GetUpCheck::Install();
	ProcessHitData::Install();
	Stagger::Install();
	Bump::Install();
	Kill::Install();
	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
	return true;
}
