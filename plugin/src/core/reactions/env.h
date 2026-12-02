#pragma once
// Environment-aware reactions (reactions/env.cpp): walls and low railings behind a stumbling NPC
// (balancerCollisionsReaction, fallOverWall), drop-offs ahead (teeter), stairs/steep slopes while down
// (rollDownStairs), and water immersion (buoyancy).

namespace delirium
{
	struct EnvState
	{
		float nextCheck{ 0.0f };    // age of next probe (throttled to ~10 Hz)
		bool  wall{};               // balancerCollisionsReaction or fallOverWall sent
		bool  teeter{};             // teeter sent near a drop-off
		bool  stairs{};             // rollDownStairs active on a slope / stairs
		float stairsStill{ 0.0f };  // seconds moving slowly while rollDownStairs is active
		bool  water{};              // buoyancy active in water
	};
}
