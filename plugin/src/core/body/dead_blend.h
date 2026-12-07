#pragma once

// Dead Blending (Daniel Holden, Epic Games / UE 5.3+): velocity-continuous transitions from physics back to Skyrim's
// live animation — both for standing recovery and for ragdoll -> get-up entry.
//
// Instead of linearly cross-fading a still-drifting physics pose (which kinks velocity at start/end and ghosts across
// root snaps), Dead Blending captures the outgoing COM world transform + per-bone local rotations and their velocities
// at the transition frame, extrapolates them forward with an exponentially decaying velocity (half-life), and blends
// into Skyrim's live animated pose with a C2 quintic smootherstep and hierarchical follow-through (pelvis/legs settle
// slightly ahead of upper torso, arms and head).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace delirium
{
	struct DeadBlend
	{
		bool  active{};
		float elapsed{};
		float duration{ 0.4f };
		float halfLife{ 0.12f };

		// 1-frame rolling history (updated every pose copy before blend starts)
		bool              havePrev{};
		float             prevAge{ -1.0f };
		RE::NiPoint3      prevComPos{};
		Q                 prevComRot{};
		std::array<Q, 21> prevLocal{};
		// EMA-smoothed outgoing velocities (world game-units/s for COM pos, rad/s for rotations)
		RE::NiPoint3       trackComVel{};
		V3                 trackComAngVel{};
		std::array<V3, 21> trackLocalAngVel{};

		// Frozen snapshot at transition start (t = 0)
		RE::NiPoint3       comPos0{};
		RE::NiPoint3       comVel0{};
		Q                  comRot0{};
		V3                 comAngVel0{};
		std::array<Q, 21>  localRot0{};
		std::array<V3, 21> localAngVel0{};

		[[nodiscard]] bool Active() const { return active; }
		[[nodiscard]] bool Done() const { return active && elapsed >= TotalDuration(); }

		// Last part finishes at maxDelay + duration (hierarchical lag adds at most 0.06 s on arms/head)
		[[nodiscard]] float TotalDuration() const { return duration + 0.06f; }

		void Stop()
		{
			active = false;
			elapsed = 0.0f;
		}

		void Reset()
		{
			Stop();
			havePrev = false;
			prevAge = -1.0f;
			trackComVel = {};
			trackComAngVel = {};
			trackLocalAngVel.fill({});
		}

		void Step(float a_dt)
		{
			if (Active()) {
				elapsed += std::max(a_dt, 0.0f);
			}
		}

		// Per-part hierarchical follow-through: pelvis/legs settle first, upper spine next, arms/head trail naturally
		static constexpr float PartDelay(std::size_t a_part)
		{
			if (a_part <= 9) {
				return 0.0f;  // pelvis, legs, lower/mid spine
			}
			if (a_part == 10 || a_part == 13 || a_part == 17) {
				return 0.03f;  // chest, clavicles
			}
			return 0.06f;  // neck, head, arms, hands
		}

		static constexpr float PartDurScale(std::size_t a_part)
		{
			if (a_part <= 9) {
				return 0.90f;
			}
			if (a_part == 10 || a_part == 13 || a_part == 17) {
				return 0.95f;
			}
			return 1.00f;
		}

		// Quintic smootherstep descending 1 -> 0 with zero first and second derivatives at both endpoints (C2 continuous)
		static float WeightDown(float a_u)
		{
			const float u = std::clamp(a_u, 0.0f, 1.0f);
			const float s = u * u * u * (u * (u * 6.0f - 15.0f) + 10.0f);
			return 1.0f - s;
		}

		// Integral of exp(-lambda * tau) from 0 to t: exact closed-form damped extrapolation time
		[[nodiscard]] float DecayTime() const
		{
			constexpr float kLn2 = 0.69314718f;
			const float     hl = std::max(halfLife, 0.02f);
			const float     lam = kLn2 / hl;
			return (1.0f - std::exp(-lam * elapsed)) / lam;
		}

		static Q QuatExp(const V3& a_rotVec)
		{
			const float a = std::sqrt(a_rotVec.x * a_rotVec.x + a_rotVec.y * a_rotVec.y + a_rotVec.z * a_rotVec.z);
			if (a < 1e-6f) {
				return { 0.0f, 0.0f, 0.0f, 1.0f };
			}
			const float s = std::sin(0.5f * a) / a;
			return { a_rotVec.x * s, a_rotVec.y * s, a_rotVec.z * s, std::cos(0.5f * a) };
		}

		static V3 AngVelFromDelta(const Q& a_prev, const Q& a_cur, float a_dt)
		{
			// dq = cur * conj(prev) so dq * prev = cur
			Q dq{
				a_cur.w * (-a_prev.x) + a_cur.x * a_prev.w + a_cur.y * (-a_prev.z) - a_cur.z * (-a_prev.y),
				a_cur.w * (-a_prev.y) - a_cur.x * (-a_prev.z) + a_cur.y * a_prev.w + a_cur.z * (-a_prev.x),
				a_cur.w * (-a_prev.z) + a_cur.x * (-a_prev.y) - a_cur.y * (-a_prev.x) + a_cur.z * a_prev.w,
				a_cur.w * a_prev.w - a_cur.x * (-a_prev.x) - a_cur.y * (-a_prev.y) - a_cur.z * (-a_prev.z),
			};
			if (dq.w < 0.0f) {
				dq = { -dq.x, -dq.y, -dq.z, -dq.w };
			}
			const float s = std::sqrt(dq.x * dq.x + dq.y * dq.y + dq.z * dq.z);
			if (s < 1e-6f || a_dt <= 1e-4f) {
				return {};
			}
			const float k = (2.0f * std::atan2(s, dq.w)) / (s * a_dt);
			return { dq.x * k, dq.y * k, dq.z * k };
		}

		static V3 ClampVec(const V3& a_v, float a_max)
		{
			const float l = std::sqrt(a_v.x * a_v.x + a_v.y * a_v.y + a_v.z * a_v.z);
			if (l <= a_max || l < 1e-6f) {
				return a_v;
			}
			const float s = a_max / l;
			return { a_v.x * s, a_v.y * s, a_v.z * s };
		}

		static RE::NiPoint3 ClampPoint(const RE::NiPoint3& a_v, float a_max)
		{
			const float l = a_v.Length();
			return (l > a_max && l > 1e-6f) ? a_v * (a_max / l) : a_v;
		}
	};
}
