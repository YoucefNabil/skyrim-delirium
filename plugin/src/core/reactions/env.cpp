// Environment-aware reactions (reactions/env.h): walls, low railings, ledges, stairs/slopes and water.
// Probed via Delirium's local world BVH raycast (collision.cpp) and Skyrim's cell water height.
#include "shared.h"

namespace delirium
{
	namespace
	{
		void StopMsg(NmAgent* a_agent, NmWorld* a_world, const char* a_name)
		{
			dl.nm_msg_begin(a_agent, a_name);
			dl.nm_msg_set_bool(a_agent, "start", 0);
			dl.nm_msg_send(a_agent, a_world);
		}
	}

	void Engine::StopEnv(Active& a, bool a_keepWater)
	{
		if (a.env.wall) {
			StopMsg(a.agent, a.world, "balancerCollisionsReaction");
			StopMsg(a.agent, a.world, "fallOverWall");
			a.env.wall = false;
		}
		if (a.env.teeter) {
			StopMsg(a.agent, a.world, "teeter");
			a.env.teeter = false;
		}
		if (a.env.stairs) {
			StopMsg(a.agent, a.world, "rollDownStairs");
			a.env.stairs = false;
			a.env.stairsStill = 0.0f;
		}
		if (!a_keepWater && a.env.water) {
			StopMsg(a.agent, a.world, "buoyancy");
			a.env.water = false;
		}
	}

	void Engine::StepEnv(Active& a, RE::Actor* a_actor, float a_dt)
	{
		if (!environment_ || !collision_ || !a_actor) {
			return;
		}
		float cp[3]{}, cv[3]{};
		dl.nm_agent_get_com(a.agent, cp, cv);
		const float hSpeed = std::sqrt(cv[0] * cv[0] + cv[1] * cv[1]);

		// active rollDownStairs: turn off once settled or when the ground script ends (Still / Limp)
		if (a.env.stairs) {
			a.env.stairsStill = hSpeed < 0.35f ? a.env.stairsStill + a_dt : 0.0f;
			if (a.env.stairsStill >= 0.5f || a.ground.ended || a.env.water) {
				StopMsg(a.agent, a.world, "rollDownStairs");
				a.env.stairs = false;
				a.env.stairsStill = 0.0f;
			}
		}

		if (a.age < a.env.nextCheck) {
			return;
		}
		a.env.nextCheck = a.age + 0.1f;

		// 1. Water immersion (while down or dying on her feet)
		if (a.IsDown() || a.IsPinned()) {
			if (auto* cell = a_actor->GetParentCell()) {
				const RE::NiPoint3 worldPos = a.origin + RE::NiPoint3(cp[0], cp[1], cp[2]) / kUnit;
				float              waterZ = 0.0f;
				const bool         hasWater = cell->GetWaterHeight(worldPos, waterZ) && std::isfinite(waterZ) && waterZ > -1e6f && waterZ < 1e6f;
				const bool         submerged = hasWater && worldPos.z < waterZ - 10.0f;
				if (submerged && !a.env.water) {
					if (a.env.stairs) {
						StopMsg(a.agent, a.world, "rollDownStairs");
						a.env.stairs = false;
						a.env.stairsStill = 0.0f;
					}
					const float wz = (waterZ - a.origin.z) * kUnit;
					const float pt[3]{ cp[0], cp[1], wz };
					const float up[3]{ 0.0f, 0.0f, 1.0f };
					dl.nm_msg_begin(a.agent, "buoyancy");
					dl.nm_msg_set_bool(a.agent, "start", 1);
					dl.nm_msg_set_vec3(a.agent, "surfacePoint", pt);
					dl.nm_msg_set_vec3(a.agent, "surfaceNormal", up);
					dl.nm_msg_set_float(a.agent, "buoyancy", a.death ? 1.08f : 1.15f);
					dl.nm_msg_set_float(a.agent, "chestBuoyancy", 0.4f);
					dl.nm_msg_set_float(a.agent, "damping", 3.0f);
					dl.nm_msg_set_bool(a.agent, "righting", 1);
					dl.nm_msg_set_float(a.agent, "rightingStrength", 0.3f);
					dl.nm_msg_set_float(a.agent, "rightingTime", 2.5f);
					if (dl.nm_msg_send(a.agent, a.world) < 0) {
						logger::error("  buoyancy: {}", LastError());
					} else {
						a.env.water = true;
						logger::info("{:08X}: submerged (surface {:.2f} m): buoyancy", a_actor->GetFormID(), wz);
					}
				} else if (!submerged && a.env.water) {
					StopMsg(a.agent, a.world, "buoyancy");
					a.env.water = false;
				}
			}
		}

		// 2. Stairs / steep slope while down in Skyrim's ragdoll (before Limp / Still)
		if (a.IsTorqueMode() && !a.env.stairs && !a.env.water && !a.ground.ended && hSpeed > 0.7f) {
			const float dir[3]{ cv[0] / hSpeed, cv[1] / hSpeed, 0.0f };
			const float down[3]{ 0.0f, 0.0f, -1.0f };
			const float p0[3]{ cp[0], cp[1], cp[2] + 0.3f };
			const float p1[3]{ cp[0] + dir[0] * 0.65f, cp[1] + dir[1] * 0.65f, cp[2] + 0.4f };
			float       d0 = 0.0f, n0[3]{}, d1 = 0.0f, n1[3]{};
			const bool  hit0 = dl.nm_world_raycast(a.world, p0, down, 1.5f, &d0, n0) > 0;
			const bool  hit1 = dl.nm_world_raycast(a.world, p1, down, 2.5f, &d1, n1) > 0;
			const float z0 = p0[2] - d0, z1 = p1[2] - d1;
			const bool  steep = hit0 && n0[2] > 0.1f && n0[2] < 0.86f && (n0[0] * dir[0] + n0[1] * dir[1]) > 0.2f;
			const bool  dropStep = hit0 && hit1 && (z0 - z1) > 0.28f;
			if (steep || dropStep) {
				const float rollDir[3]{ dir[0], dir[1], -0.35f };
				dl.nm_msg_begin(a.agent, "rollDownStairs");
				dl.nm_msg_set_bool(a.agent, "start", 1);
				dl.nm_msg_set_bool(a.agent, "useCustomRollDir", 1);
				dl.nm_msg_set_vec3(a.agent, "customRollDir", rollDir);
				dl.nm_msg_set_float(a.agent, "forcemag", 0.7f);
				dl.nm_msg_set_float(a.agent, "stiffness", a.death ? 7.0f : 11.0f);
				dl.nm_msg_set_float(a.agent, "damping", 1.2f);
				dl.nm_msg_set_float(a.agent, "stiffnessDecayTime", 2.5f);
				dl.nm_msg_set_float(a.agent, "stiffnessDecayTarget", 4.0f);
				if (dl.nm_msg_send(a.agent, a.world) < 0) {
					logger::error("  rollDownStairs: {}", LastError());
				} else {
					a.env.stairs = true;
					a.env.stairsStill = 0.0f;
					logger::info("{:08X}: tumbling down {} ({:.1f} m/s): rollDownStairs", a_actor->GetFormID(),
						dropStep ? "stairs" : "a steep slope", hSpeed);
				}
			}
			return;
		}

		// 3. Stumbling on her feet (or dying-on-feet Fight/Stagger): walls, low railings, and cliff/ledge drop-offs
		const bool canProbeStanding =
			a.phase == Active::Phase::Upright ||
			(a.IsPinned() && (!a.feet.started || (a.feet.style != DeathStyle::Knees && a.feet.style != DeathStyle::Crawl)));
		if (!canProbeStanding || a.env.wall || a.env.teeter || hSpeed < 0.55f) {
			return;
		}

		float pp[3]{}, pq[4]{};
		dl.nm_agent_get_part_transform(a.agent, 0, pp, pq);
		const float dir[3]{ cv[0] / hSpeed, cv[1] / hSpeed, 0.0f };
		const float down[3]{ 0.0f, 0.0f, -1.0f };
		const float footZ = GroundZ(a, pp);

		// 3a. Wall or low railing along travel
		float dist = 0.0f, n[3]{};
		if (dl.nm_world_raycast(a.world, pp, dir, 1.05f, &dist, n) > 0 && std::abs(n[2]) < 0.45f && (n[0] * dir[0] + n[1] * dir[1]) < -0.35f) {
			const float hp[3]{ pp[0] + dir[0] * dist, pp[1] + dir[1] * dist, pp[2] };
			// check if upper body clears it (low railing / fence / table) with a drop behind it -> fallOverWall
			const float hiFrom[3]{ pp[0], pp[1], pp[2] + 0.55f };
			float       hiDist = 0.0f, hiN[3]{};
			const bool  hiClear = dl.nm_world_raycast(a.world, hiFrom, dir, dist + 0.65f, &hiDist, hiN) <= 0 || hiDist > dist + 0.35f;
			if (hiClear) {
				const float behind[3]{ hp[0] + dir[0] * 0.45f, hp[1] + dir[1] * 0.45f, hp[2] + 0.25f };
				float       bDist = 0.0f, bN[3]{};
				const bool  bHit = dl.nm_world_raycast(a.world, behind, down, 2.5f, &bDist, bN) > 0;
				if (!bHit || (behind[2] - bDist) < footZ - 0.6f) {
					const float nl = std::sqrt(n[0] * n[0] + n[1] * n[1]);
					const float edge[3]{ nl > 1e-4f ? -n[1] / nl : 0.0f, nl > 1e-4f ? n[0] / nl : 1.0f, 0.0f };
					dl.nm_msg_begin(a.agent, "fallOverWall");
					dl.nm_msg_set_bool(a.agent, "start", 1);
					dl.nm_msg_set_bool(a.agent, "useSpecifiedPoint", 1);
					dl.nm_msg_set_vec3(a.agent, "fallOverPoint", hp);
					dl.nm_msg_set_vec3(a.agent, "fallOverEdge", edge);
					dl.nm_msg_set_float(a.agent, "bodyTwist", 0.7f);
					dl.nm_msg_set_float(a.agent, "magOfForce", 0.45f);
					dl.nm_msg_set_float(a.agent, "bodyStiffness", 9.0f);
					dl.nm_msg_set_float(a.agent, "damping", 0.5f);
					if (dl.nm_msg_send(a.agent, a.world) < 0) {
						logger::error("  fallOverWall: {}", LastError());
					} else {
						a.env.wall = true;
						logger::info("{:08X}: stumbling over a low railing ({:.2f} m ahead): fallOverWall", a_actor->GetFormID(), dist);
					}
					return;
				}
			}
			// full wall / pillar / furniture -> balancerCollisionsReaction (impact + slump/drape)
			dl.nm_msg_begin(a.agent, "balancerCollisionsReaction");
			dl.nm_msg_set_bool(a.agent, "start", 1);
			dl.nm_msg_set_vec3(a.agent, "objectBehindVictimPos", hp);
			dl.nm_msg_set_vec3(a.agent, "objectBehindVictimNormal", n);
			dl.nm_msg_set_int(a.agent, "numStepsTillSlump", 2);
			dl.nm_msg_set_float(a.agent, "stable2SlumpTime", 0.8f);
			if (dl.nm_msg_send(a.agent, a.world) < 0) {
				logger::error("  balancerCollisionsReaction: {}", LastError());
			} else {
				a.env.wall = true;
				logger::info("{:08X}: stumbling into a wall ({:.2f} m ahead): balancerCollisionsReaction", a_actor->GetFormID(), dist);
			}
			return;
		}

		// 3b. Drop-off / cliff / bridge edge ahead -> teeter
		if (pp[2] - footZ < 1.3f) {
			const float ahead[3]{ pp[0] + dir[0] * 0.70f, pp[1] + dir[1] * 0.70f, pp[2] + 0.15f };
			float       aDist = 0.0f, aN[3]{};
			const bool  aHit = dl.nm_world_raycast(a.world, ahead, down, 3.2f, &aDist, aN) > 0;
			if (!aHit || (ahead[2] - aDist) < footZ - 1.5f) {
				const float sx = -dir[1] * 0.6f, sy = dir[0] * 0.6f;
				const float ex = pp[0] + dir[0] * 0.45f, ey = pp[1] + dir[1] * 0.45f;
				const float eL[3]{ ex + sx, ey + sy, footZ };
				const float eR[3]{ ex - sx, ey - sy, footZ };
				dl.nm_msg_begin(a.agent, "teeter");
				dl.nm_msg_set_bool(a.agent, "start", 1);
				dl.nm_msg_set_vec3(a.agent, "edgeLeft", eL);
				dl.nm_msg_set_vec3(a.agent, "edgeRight", eR);
				dl.nm_msg_set_float(a.agent, "reactDistance", 0.6f);
				dl.nm_msg_set_bool(a.agent, "useHeadLook", 1);
				dl.nm_msg_set_bool(a.agent, "callHighFall", 1);
				dl.nm_msg_set_bool(a.agent, "leanAway", 1);
				dl.nm_msg_set_float(a.agent, "teeterTime", 1.8f);
				if (dl.nm_msg_send(a.agent, a.world) < 0) {
					logger::error("  teeter: {}", LastError());
				} else {
					a.env.teeter = true;
					logger::info("{:08X}: stumbling near a drop-off: teeter", a_actor->GetFormID());
				}
			}
		}
	}
}
