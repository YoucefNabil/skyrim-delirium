#pragma once
// Wounds that stay. A hit low on her body weakens what it hit until it heals: a leg hit that leg's muscles (Delirium's
// injury: its hip, knee and ankle push with less, so she limps on it, and a second hit can take it from under her), a
// hip hit both legs at half, a gut hit her spine (she folds over it). Kept per NPC (Engine::wounds_) across her times in
// Delirium and fading over [Wounds] fHealTime. Engine::Wound (reactions/wounds.cpp) adds them, ApplyWounds puts them
// on her body. Any wound, here or not, is also where her hand goes on the ground (Active::hurtPart).

#include "vec.h"

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace delirium
{
	enum class WoundSite : std::uint8_t
	{
		None,  // upper chest / neck / head: no lasting limb weakness
		LegL,
		LegR,
		Hips,
		Gut,
		ArmL,
		ArmR,
	};

	// Delirium's parts: 0 pelvis, 1-3 left thigh / shin / foot, 4-6 right, 7-8 lower spine, 13-16 left arm, 17-20 right arm
	constexpr WoundSite SiteOf(int a_part)
	{
		return a_part == 0                  ? WoundSite::Hips :
		       a_part >= 1 && a_part <= 3   ? WoundSite::LegL :
		       a_part >= 4 && a_part <= 6   ? WoundSite::LegR :
		       a_part == 7 || a_part == 8   ? WoundSite::Gut :
		       a_part >= 13 && a_part <= 16 ? WoundSite::ArmL :
		       a_part >= 17 && a_part <= 20 ? WoundSite::ArmR :
		                                      WoundSite::None;
	}

	struct Wounds
	{
		float legL{}, legR{}, gut{}, armL{}, armR{};  // how hurt (0..1) when last hit
		int   part{ -1 };             // the last wound: its Delirium part
		V3    local{};                // and where on it, in the part's frame (m)
		std::chrono::steady_clock::time_point at{};

		// the share still hurting now, healing linearly over a_heal s
		[[nodiscard]] float Left(float a_heal) const
		{
			const float t = std::chrono::duration<float>(std::chrono::steady_clock::now() - at).count();
			return a_heal > 0.0f ? std::clamp(1.0f - t / a_heal, 0.0f, 1.0f) : 0.0f;
		}
	};
}
