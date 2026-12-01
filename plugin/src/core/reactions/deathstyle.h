#pragma once
// How she dies on her feet. The killing blow lands (its stand.lethal row: the shot, the stumble), then a style carries
// it on, picked by where the blow landed (the reaction table's death rows):
//   fight    she fights it, stumbling, until her strength goes (the row's collapse)
//   stagger  she keeps stumbling on along the blow, a few steps, and drops
//   knees    the knees go: she sinks onto them, hangs there looking at her killer, and topples (Delirium's kneel)
//   crawl    she goes down forward and crawls away from her killer, slower, until she stops
//   flop     dead on the spot: every muscle lets go (stand.lethal.flop: the shot at no health)
// Engine::StartDeathStyle (reactions/deathstyle.cpp) starts it after the blow's reaction; StepDeathStyle runs it while
// she is pinned and says when she is down.

#include "vec.h"

#include <cstdint>

namespace delirium
{
	enum class DeathStyle : std::uint8_t
	{
		Fight,
		Stagger,
		Knees,
		Crawl,
		Flop,
	};

	inline constexpr const char* kDeathStyles[]{ "fight", "stagger", "knees", "crawl", "flop" };

	constexpr const char* StyleName(DeathStyle a_style) { return kDeathStyles[static_cast<int>(a_style)]; }

	// what the style says each update while she is pinned
	enum class StyleStep : std::uint8_t
	{
		Free,   // nothing of its own: the usual down check lets her go
		Holds,  // she stays pinned whatever that check says (kneeling, crawling)
		Down,   // she is down now: let her go
	};

	struct FeetDeath
	{
		DeathStyle style{};
		bool       picked{};      // at her killing blow, once (a second blow in the same moment keeps it)
		bool       started{};     // its behaviours sent (StartDeathStyle), once
		int        step{};        // the style's own steps (deathstyle.cpp)
		float      at{ -1.0f };   // age the next step is due (-1: none, or it waits for her to be down)
		V3         away{};        // flat: the way the killing blow went, away from her killer
	};
}
