#pragma once
// What she does on the ground, alive or dying: a script of phases played one after the other, each with its own length.
// Alive, it starts once she is down and the reaction table's down rows pick it from what took her down (the cause);
// dying, StartDying plans it from the die rows. Engine::StepGround (reactions/ground.cpp) starts each phase when it is
// due and sends its behaviours to Delirium.

#include "vec.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace delirium
{
	enum class GroundAct : std::uint8_t
	{
		Writhe,  // bodyWrithe, the whole body (alive: amp / period from how hard; dying: weak, its own muscles)
		Roll,    // a writhe that rolls her over (burning)
		Foetal,  // curled up
		Still,   // lying still with her muscles on (alive: until Skyrim's get-up)
		Clutch,  // hurt: a hand on her wound, looking at whoever did it, legs drawn up and pushing (injuredOnGround)
		Shock,   // a corpse: convulsing from lightning before slumping / limp
		Freeze,  // a corpse: curled up shivering from frost before stiff limp
		Limp,    // a corpse: every muscle lets go
		Spasm,   // a corpse: her legs twitch and kick (electrocute on the legs only), the rest loose
		Slump,   // a corpse: these parts let go, the others hold on a little (bodyRelax by mask)
	};

	struct GroundPhase
	{
		GroundAct   act{};
		float       time{ -1.0f };  // s it lasts; -1: until she is let go (the last phase)
		float       amp{ -1.0f }, period{ -1.0f }, stiffness{ -1.0f };  // a writhe's size, s per cycle, muscles; a spasm's kick (m/s)
		float       relax{ -1.0f };  // Limp: how loose (bodyRelax relaxation, -1: plain)
		bool        dying{};         // a corpse's: weak muscles, heavy damping
		bool        roll{};          // Writhe: roll over (burning)
		bool        shock{}, shiver{};  // electrocute on top: the current still in her, or the cold's shiver
		bool        stop{ true };    // stops what played before (false: a spasm or slump goes on from the last one)
		int         part{ -1 };      // Clutch: the wounded Delirium part (-1: her belly)
		V3          local{};         // and where on it, in its frame (m)
		std::string masks;           // Slump: the joints that let go now (Delirium masks, comma-separated)
		std::string why;             // the log: the row it came from
	};

	struct GroundScript
	{
		// what took her down (alive): read when her reaction on the ground starts. Burning rolls, shock convulses, frost
		// curls up shivering; harder is longer and bigger
		float downFor{};        // s she reacts once she is down (0: she doesn't)
		float oomph{};
		int   element{ -1 };

		std::vector<GroundPhase> phases;  // planned (dying), or built from the cause when it starts (alive)
		std::size_t              next{};  // the phase to start next
		float                    startAt{ -1.0f };   // age the first phase starts at the latest (-1: nothing planned)
		float                    downFrom{ -1.0f };  // and from this age on, as soon as she is down (-1: only at startAt)
		bool                     dying{};            // a corpse's: only in Skyrim's ragdoll, no longer pinned
		float                    phaseEnd{ -1.0f };  // age the running phase hands over (-1: none running, or the last)
		bool                     ended{};            // the last phase has started

		[[nodiscard]] bool Planned() const { return startAt >= 0.0f; }
		[[nodiscard]] bool Running() const { return phaseEnd >= 0.0f; }  // a phase with a next one after it
		[[nodiscard]] bool Busy() const { return Planned() || Running(); }

		// alive: her reaction starts at a_at, built from the cause then
		void PlanDown(float a_at)
		{
			Stop();
			startAt = a_at;
		}
		// the running phase goes on until a_until at least
		void ExtendTo(float a_until)
		{
			if (Running()) {
				phaseEnd = std::max(phaseEnd, a_until);
			}
		}
		void Stop()
		{
			phases.clear();
			next = 0;
			startAt = downFrom = phaseEnd = -1.0f;
			dying = ended = false;
		}
	};
}
