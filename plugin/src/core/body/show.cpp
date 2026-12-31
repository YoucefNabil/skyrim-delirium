// What the renderer reads for her bones: Delirium's finished pose, never one being written.
//
// Skyrim's render threads build each skinned mesh's bone matrices (SkyrimSE AE +E4FF90, once a frame, from
// NiSkinInstance::boneWorldTransforms) while the animation update of the next frame runs. From RefreshBones to the end
// of WriteBones the bones hold Skyrim's animated pose, then ours bone by bone: a mesh skinned in that window drew a mix
// (in a stagger, far from ours: the face at the shoulder, a second pair of arms). Seen with a Cheat Engine read
// breakpoint on NPC Head: the renderer read it 844 times inside that window in 5 s.
//
// So while Delirium writes her bones, her meshes read their bones from Active::shown, a copy made once the pose is done.
//
// The copy itself changes only between render frames. Show used to update it in place, but Show runs while the
// renderer is partway through the frame (half the time some of her skins were built, never none): her head mesh drew
// last frame's pose and her brows, eyes, beard and hair this one's, 3-7 units apart, in about 1 frame in 40 (they
// sank in, floated, the eyes popped through; seen with a ce-mcp log of the face skins' matrix builds). Show now leaves
// the finished pose in Bone::next and PublishShown, at IDXGISwapChain::Present (hooks.cpp), copies it into what the
// skins read: one frame, one pose. Skyrim starts its next render frame right after Present, so the pose is drawn in
// the same frame as before when Show came after the renderer, which was the other half of the time.
//
// Physics mods that write her bones' world transforms (SMP: FSMP, HDT-SMP; cloth, hair, SMP breasts) do it after Show:
// FSMP at its frame sync, about 1.4 ms after Show and before her meshes are drawn; Skyrim's own update writes them
// back from local before Present. The copy never had them: her SMP parts hung fixed or snapped. So the host calls
// FrameSync right after that sync point (the call FSMP hooks, chained after it): the bones written over since Show
// (world no longer parent * local) go into her next pose, each where it is now from the nearest copied bone above it,
// and the pose is published there, with Present only a fallback for frames with no sync.
#include "shared.h"

namespace delirium
{
	namespace
	{
		using Bones = decltype(ShownPose::bones);

		// a render thread may have read a pointer into a copy just before we turned it back: keep copies 1 s before freeing
		std::mutex                                                           g_retiredLock;
		std::vector<std::pair<std::chrono::steady_clock::time_point, Bones>> g_retired;

		void Retire(Bones&& a_bones)
		{
			const auto       now = std::chrono::steady_clock::now();
			std::scoped_lock l(g_retiredLock);
			std::erase_if(g_retired, [&](const auto& r) { return now - r.first > std::chrono::seconds(1); });
			if (!a_bones.empty()) {
				g_retired.emplace_back(now, std::move(a_bones));
			}
		}

		// every pose her skins read, and their bones: Show and Unshow (animation threads, under lock_) and PublishShown
		// (Present, main thread). Never takes lock_ itself: AfterPose holds that through the physics
		std::mutex              g_showLock;
		std::vector<ShownPose*> g_shown;

		::CRITICAL_SECTION* SkinLock(RE::NiSkinInstance* a_skin) { return reinterpret_cast<::CRITICAL_SECTION*>(&a_skin->lock); }

		// her skins all at once, never waiting: false (none held) while a render thread builds one's matrices (it holds
		// the skin's lock for that)
		bool LockSkins(const ShownPose& a_p)
		{
			std::size_t n = 0;
			while (n < a_p.skins.size() && TryEnterCriticalSection(SkinLock(a_p.skins[n].get()))) {
				++n;
			}
			if (n == a_p.skins.size()) {
				return true;
			}
			while (n > 0) {
				LeaveCriticalSection(SkinLock(a_p.skins[--n].get()));
			}
			return false;
		}
		void UnlockSkins(const ShownPose& a_p)
		{
			for (auto& s : a_p.skins) {
				LeaveCriticalSection(SkinLock(s.get()));
			}
		}

		void Publish(ShownPose& a_p)
		{
			for (auto& [node, b] : a_p.bones) {
				b.drawn = b.next;
			}
			++a_p.published;
		}

		// written as a world transform by someone since its parent's update (SMP writes world only): no longer parent * local
		bool WrittenOver(const RE::NiAVObject* a_node, const RE::NiAVObject* a_parent)
		{
			const auto  e = a_parent->world * a_node->local;
			const auto& w = a_node->world;
			if ((e.translate - w.translate).Length() > 0.01f) {
				return true;
			}
			for (int i = 0; i < 3; ++i) {
				for (int j = 0; j < 3; ++j) {
					if (std::abs(e.rotate.entry[i][j] - w.rotate.entry[i][j]) > 1e-3f) {
						return true;
					}
				}
			}
			return false;
		}

		// what a physics mod wrote over her bones since Show, into her next pose: each such bone where it is now from the
		// bone above it, put on that bone as we pose it. Her pose moved since Show only as a whole (her root), so the rest
		// stays as Show copied it.
		void PhysicsIn(ShownPose& a_p)
		{
			if (a_p.writing.load(std::memory_order_acquire)) {
				return;
			}
			for (auto& f : a_p.follow) {
				if (f.node->parent == f.parent.get() && f.anchor->world.scale > 1e-4f && WrittenOver(f.node.get(), f.parent.get())) {
					f.bone->next = f.anchorBone->next * (f.anchor->world.Invert() * f.node->world);
				}
			}
		}

		void PublishOne(ShownPose& a_p)
		{
			// a render thread still on one of her skins: her pose waits for the next frame (never twice in a row: a
			// torn frame rather than a stuck pose)
			const bool locked = LockSkins(a_p);
			if (!locked && !a_p.heldLast) {
				a_p.heldLast = true;
				++a_p.held;
				return;
			}
			Publish(a_p);
			a_p.heldLast = false;
			if (locked) {
				UnlockSkins(a_p);
			}
		}

		void PublishAll()
		{
			for (auto* p : g_shown) {
				PublishOne(*p);
			}
		}

		std::atomic<bool> g_synced{ false };  // FrameSync ran since the last Present: it published this frame's poses

		void ClearShownLocked(ShownPose& p, bool a_log)
		{
			std::erase(g_shown, &p);
			if (p.skins.empty()) {
				return;
			}
			// the skins are kept alive by p.skins; their bones may be gone with her 3D (only their addresses are used)
			for (auto& skin : p.skins) {
				if (!skin->skinData || !skin->bones || !skin->boneWorldTransforms) {
					continue;
				}
				EnterCriticalSection(SkinLock(skin.get()));
				for (std::uint32_t i = 0; i < skin->skinData->bones; ++i) {
					auto* b = skin->bones[i];
					if (const auto it = b ? p.bones.find(b) : p.bones.end(); it != p.bones.end() && skin->boneWorldTransforms[i] == &it->second.drawn) {
						skin->boneWorldTransforms[i] = &b->world;
					}
				}
				LeaveCriticalSection(SkinLock(skin.get()));
			}
			if (a_log) {
				// trace: poses drawn, and held back a frame (a skin mid-build at Present)
				logger::info("shown: {} poses drawn, {} held a frame", p.published, p.held);
			}
			p.skins.clear();
			p.follow.clear();
			Retire(std::move(p.bones));
			p.bones.clear();
			p.lastNodeCount = 0;
			p.scanTick = 0;
			p.published = p.held = 0;
			p.heldLast = false;
			p.haveComWorld = p.haveTopWorld = false;
			p.writing.store(false, std::memory_order_release);
		}
	}

	ShownPose::~ShownPose()
	{
		std::scoped_lock l(g_showLock);
		ClearShownLocked(*this, false);
	}

	void PublishShown()
	{
		if (g_synced.exchange(false)) {
			return;
		}
		std::scoped_lock l(g_showLock);
		PublishAll();
	}

	void FrameSync()
	{
		Engine::Get().SweepStale();
		std::scoped_lock l(g_showLock);
		for (auto* p : g_shown) {
			PhysicsIn(*p);
		}
		PublishAll();
		g_synced = true;
	}

	void Engine::Show(Active& a, RE::NiAVObject* a_root)
	{
		auto&            p = a.shown;
		std::scoped_lock l(g_showLock);
		// the finished pose, drawn from the next frame (nodes still in her 3D this frame only: gear taken off takes its bones along)
		for (auto& [node, b] : p.bones) {
			if (a.drawnWorld.contains(node)) {
				b.next = node->world;
			}
		}
		if (a_root) {
			p.topWorld = a_root->world;
			p.haveTopWorld = true;
		}
		if (a.com) {
			p.comWorld = a.com->world;
			p.haveComWorld = true;
		}
		auto isBelowCom = [&](RE::NiAVObject* a_node) {
			for (auto* up = a_node; up; up = up->parent) {
				if (up == a.com) {
					return true;
				}
			}
			return false;
		};
		const bool nodesChanged = a.drawnWorld.size() != p.lastNodeCount;
		const bool needScan = p.skins.empty() || nodesChanged || ++p.scanTick >= 30;
		bool       addedBones = false;
		if (needScan) {
			p.scanTick = 0;
			// meshes that still read the live bones (new ones: gear put on, blood decals) move over to the copy
			a.nodeStack.clear();
			a.nodeStack.push_back(a_root);
			while (!a.nodeStack.empty()) {
				auto* n = a.nodeStack.back();
				a.nodeStack.pop_back();
				if (auto* g = n->AsGeometry()) {
					auto* skin = g->GetGeometryRuntimeData().skinInstance.get();
					if (skin && skin->skinData && skin->bones && skin->boneWorldTransforms) {
						bool moved = false;
						EnterCriticalSection(SkinLock(skin));
						for (std::uint32_t i = 0; i < skin->skinData->bones; ++i) {
							auto* b = skin->bones[i];
							if (b && skin->boneWorldTransforms[i] == &b->world && a.drawnWorld.contains(b)) {
								auto [it, inserted] = p.bones.try_emplace(b, ShownPose::Bone{ b->world, b->world, isBelowCom(b) });
								skin->boneWorldTransforms[i] = &it->second.drawn;
								moved = true;
								addedBones |= inserted;
							}
						}
						LeaveCriticalSection(SkinLock(skin));
						if (moved && std::ranges::find(p.skins, skin, [](const auto& s) { return s.get(); }) == p.skins.end()) {
							p.skins.emplace_back(skin);
						}
					}
				}
				if (auto* node = n->AsNode()) {
					for (auto& c : node->GetChildren()) {
						if (c) {
							a.nodeStack.push_back(c.get());
						}
					}
				}
			}
		}
		// rebuild p.follow only when new bones/skins were added or the 3D node count changed (instead of sorting every frame).
		// Exclude core skeleton/ragdoll bones driven by Delirium & Skyrim (NPC Head, Spine2, Thigh/Calf/Foot, Arms, COM)
		// so a concurrent pose copy can never false-trigger WrittenOver() and tear non-SMP head/hair/boot meshes.
		if (addedBones || nodesChanged || (p.follow.empty() && !p.bones.empty())) {
			auto isCoreRigBone = [&](const RE::NiAVObject* a_node) {
				if (a_node == a.com) {
					return true;
				}
				for (std::size_t i = 0; i < 21; ++i) {
					if (a_node == a.ref[i] || a_node == a.ja[i] || a_node == a.jb[i]) {
						return true;
					}
				}
				for (const auto& b : a.sky.bodies) {
					if (a_node == b.node) {
						return true;
					}
				}
				return false;
			};
			p.follow.clear();
			std::vector<std::pair<int, ShownPose::Follow>> f;
			f.reserve(p.bones.size());
			for (auto& [node, b] : p.bones) {
				if (!node->parent || !a.drawnWorld.contains(node) || isCoreRigBone(node)) {
					continue;
				}
				int              depth = 0;
				RE::NiAVObject*  anchor{};
				ShownPose::Bone* anchorBone{};
				for (auto* up = node->parent; up; up = up->parent, ++depth) {
					if (!anchor) {
						if (const auto it = p.bones.find(up); it != p.bones.end() && a.drawnWorld.contains(up)) {
							anchor = up;
							anchorBone = &it->second;
						}
					}
				}
				if (anchor) {
					f.push_back({ depth, { RE::NiPointer(node), RE::NiPointer(node->parent), RE::NiPointer(anchor), &b, anchorBone } });
				}
			}
			std::ranges::sort(f, {}, &std::pair<int, ShownPose::Follow>::first);
			p.follow.reserve(f.size());
			for (auto& [d, e] : f) {
				p.follow.push_back(std::move(e));
			}
			p.lastNodeCount = a.drawnWorld.size();
		}
		if (p.skins.empty()) {
			return;
		}
		if (std::ranges::find(g_shown, &p) == g_shown.end()) {
			g_shown.push_back(&p);
		}
		if (!g_atPresent) {
			Publish(p);  // Present not hooked: drawn as soon as it is done
		}
	}

	void Engine::ShiftShown(Active& a, const RE::NiTransform& a_topWorld, bool a_useCom)
	{
		auto&            p = a.shown;
		std::scoped_lock l(g_showLock);
		if (p.bones.empty() || !p.haveTopWorld || p.topWorld.scale <= 1e-4f) {
			return;
		}
		auto isFiniteXform = [](const RE::NiTransform& x) {
			return std::isfinite(x.translate.x + x.translate.y + x.translate.z + x.scale) &&
			       std::isfinite(x.rotate.entry[0][0] + x.rotate.entry[1][1] + x.rotate.entry[2][2]);
		};
		auto isIdentity = [](const RE::NiTransform& x) {
			const float tr = x.rotate.entry[0][0] + x.rotate.entry[1][1] + x.rotate.entry[2][2];
			return x.translate.Length() < 1e-3f && tr > 2.99999f && std::abs(x.scale - 1.0f) < 1e-4f;
		};
		if (!isFiniteXform(a_topWorld)) {
			return;
		}
		const RE::NiTransform deltaTop = a_topWorld * p.topWorld.Invert();
		if (!isFiniteXform(deltaTop)) {
			return;
		}
		RE::NiTransform deltaCom = deltaTop;
		if (a_useCom && p.haveComWorld && p.comWorld.scale > 1e-4f && isFiniteXform(a.comWorld)) {
			const RE::NiTransform dc = a.comWorld * p.comWorld.Invert();
			if (isFiniteXform(dc)) {
				deltaCom = dc;
			}
		}
		const bool moved = !isIdentity(deltaTop) || !isIdentity(deltaCom);
		if (moved) {
			for (auto& [node, b] : p.bones) {
				b.next = (b.belowCom ? deltaCom : deltaTop) * b.next;
			}
		}
		p.topWorld = a_topWorld;
		if (a_useCom && p.haveComWorld && isFiniteXform(a.comWorld)) {
			p.comWorld = a.comWorld;
		} else if (p.haveComWorld) {
			p.comWorld = deltaTop * p.comWorld;
		}
	}

	void Engine::Unshow(Active& a)
	{
		std::scoped_lock l(g_showLock);
		ClearShownLocked(a.shown, true);
	}
}
