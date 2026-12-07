//! Tier 3 multi-skeleton balance verification (zero GTA IV data — uses skyrim_character.json).
//! Tests: (1) Standard Human, (2) Tall Giant (1.9x), (3) Short/Child (0.55x),
//! (4) Crouched/Sneaking Human, (5) Hunched Falmer-like rig with nm_build_turn_limit.
//!
//! usage: cargo run --release --example tier3_bench -- ../plugin/data/skyrim_character.json

use delirium_physics::*;
use delirium_physics::character::{nm_build_from_character, nm_init_character_file};
use glam::{Quat, Vec3};
use std::ffi::CString;

fn c(s: &str) -> CString {
    CString::new(s).unwrap()
}

fn run_balance_case(
    name: &str,
    build: *const NmBuild,
    world: *const NmWorld,
    zero_pose: Option<&[f32]>,
    spawn_states: Option<&[f32]>,
    push_ns: f32,
) -> (bool, f32, f32) {
    let dt = 1.0f32 / 60.0;
    unsafe {
        let a = nm_agent_create(build, [0.0, 0.0, 0.0].as_ptr(), 0.0, 0.35);
        assert!(!a.is_null());
        nm_agent_set_mode(a, NM_MODE_LEAD);
        nm_agent_seed_tasks(a, 777);
        let n = nm_agent_part_count(a) as usize;
        if let Some(st) = spawn_states {
            nm_agent_set_part_states(a, st.as_ptr(), n as i32);
        }
        if let Some(zp) = zero_pose {
            nm_agent_set_zero_pose(a, zp.as_ptr(), n as i32);
        }
        nm_msg_begin(a, c("bodyBalance").as_ptr());
        nm_msg_set_bool(a, c("start").as_ptr(), 1);
        nm_msg_send(a, world);

        let mut com0 = [0.0f32; 3];
        nm_agent_get_com(a, com0.as_mut_ptr(), std::ptr::null_mut());

        // Stand 2 seconds
        for _ in 0..120 {
            nm_agent_step(a, world, dt);
        }
        let stood = nm_agent_has_fallen(a) == 0;

        // Apply chest push along +Y and run 2 more seconds
        let mut chest = [0.0f32; 3];
        nm_agent_get_part_transform(a, 10, chest.as_mut_ptr(), std::ptr::null_mut());
        if stood && push_ns > 0.0 {
            nm_agent_apply_push(a, chest.as_ptr(), [0.0, push_ns, 0.0].as_ptr());
        }
        for _ in 0..120 {
            nm_agent_step(a, world, dt);
        }
        let mut com1 = [0.0f32; 3];
        nm_agent_get_com(a, com1.as_mut_ptr(), std::ptr::null_mut());
        let survived_push = nm_agent_has_fallen(a) == 0;
        let mass = nm_agent_get_mass(a);
        println!(
            "[{name:24}] mass={mass:5.1} kg | com_z: {z0:.2} -> {z1:.2} m | stood={stood:5} | push({push_ns:5.0} Ns) survived={survived_push}",
            z0 = com0[2],
            z1 = com1[2]
        );
        nm_agent_destroy(a);
        (stood && survived_push, com0[2], com1[2])
    }
}

/// Builds a crouched/hunched pose from a build's default transforms by bending hips, knees, ankles, and spine.
fn make_crouched_pose(build: *const NmBuild, hip_pitch: f32, knee_bend: f32, spine_hunch: f32) -> (Vec<f32>, Vec<f32>) {
    unsafe {
        let n = nm_build_part_count(build) as usize;
        let mut parent = vec![-1i32; n];
        let mut pos = vec![Vec3::ZERO; n];
        let mut rot = vec![Quat::IDENTITY; n];
        let mut jpos = vec![Vec3::ZERO; n];
        let mut rad = vec![0.0f32; n];
        let mut half = vec![0.0f32; n];
        for i in 0..n {
            let (mut p, mut q, mut j) = ([0.0; 3], [0.0; 4], [0.0; 3]);
            let (mut m, mut r, mut h, mut par) = (0.0, 0.0, 0.0, -1);
            nm_build_part_frame(build, i as i32, p.as_mut_ptr(), q.as_mut_ptr());
            nm_build_part_joint(build, i as i32, j.as_mut_ptr());
            nm_build_part_info(build, i as i32, &mut m, &mut r, &mut h, &mut par);
            pos[i] = Vec3::from(p);
            rot[i] = Quat::from_xyzw(q[0], q[1], q[2], q[3]).normalize();
            jpos[i] = Vec3::from(j);
            rad[i] = r;
            half[i] = h;
            parent[i] = par;
        }
        // Compute local anchors from bind pose
        let mut anchor_in_parent = vec![Vec3::ZERO; n];
        let mut anchor_in_child = vec![Vec3::ZERO; n];
        let mut rel_rot = vec![Quat::IDENTITY; n];
        for i in 1..n {
            let p = parent[i] as usize;
            anchor_in_parent[i] = rot[p].inverse() * (jpos[i] - pos[p]);
            anchor_in_child[i] = rot[i].inverse() * (jpos[i] - pos[i]);
            rel_rot[i] = (rot[p].inverse() * rot[i]).normalize();
        }
        // Find forward (+Y) and right (+X) in world at bind pose:
        // Pitch forward around +X (or -X depending on right-handed coords; let's verify: pelvis faces +Y, +Z up => +X is right, rotation around +X by -angle tilts +Z toward +Y!).
        // Check: R_x(a) * (0,0,1) = (0, -sin(a), cos(a)). So +angle tilts +Z toward -Y (backward), -angle tilts +Z toward +Y (forward).
        // For thighs (1=L, 4=R): bend thigh forward -> tilt -Z toward +Y => R_x(+hip_pitch) * (0,0,-1) = (0, +sin, -cos)!
        // For shins (2=L, 5=R): bend knee backward relative to thigh => R_x(-knee_bend)!
        // For feet (3=L, 6=R): keep feet flat on ground -> counter-rotate so foot world rot stays original!
        // For spine (7,8,9,10): lean forward -> R_x(-spine_hunch / 4.0) per segment!
        let mut extra_world = vec![Quat::IDENTITY; n];
        // Left & right thighs (1, 4): pitch forward around world +X by +hip_pitch
        extra_world[1] = Quat::from_rotation_x(hip_pitch);
        extra_world[4] = Quat::from_rotation_x(hip_pitch);
        // Shins (2, 5): bend knee backward by -knee_bend (net world = hip_pitch - knee_bend)
        extra_world[2] = Quat::from_rotation_x(-knee_bend);
        extra_world[5] = Quat::from_rotation_x(-knee_bend);
        // Spine segments (7,8,9,10): hunch forward
        for s in [7usize, 8, 9, 10] {
            extra_world[s] = Quat::from_rotation_x(-spine_hunch * 0.25);
        }

        let mut new_rot = vec![Quat::IDENTITY; n];
        let mut new_pos = vec![Vec3::ZERO; n];
        new_rot[0] = rot[0];
        new_pos[0] = pos[0];
        for i in 1..n {
            let p = parent[i] as usize;
            let base_w = (new_rot[p] * rel_rot[i]).normalize();
            new_rot[i] = if i == 3 || i == 6 {
                // Keep feet flat at original world orientation
                rot[i]
            } else {
                (extra_world[i] * base_w).normalize()
            };
            let piv = new_pos[p] + new_rot[p] * anchor_in_parent[i];
            new_pos[i] = piv - new_rot[i] * anchor_in_child[i];
        }
        // Shift whole body vertically so lowest foot rests at z = 0
        let min_z = [3usize, 6].iter().map(|&k| new_pos[k].z - (rad[k] + half[k])).fold(f32::INFINITY, f32::min);
        for p in &mut new_pos {
            p.z -= min_z;
        }
        let mut zero_pose = Vec::with_capacity(n * 7);
        let mut states = Vec::with_capacity(n * 13);
        for i in 0..n {
            let (p, q) = (new_pos[i], new_rot[i]);
            zero_pose.extend_from_slice(&[p.x, p.y, p.z, q.x, q.y, q.z, q.w]);
            states.extend_from_slice(&[p.x, p.y, p.z, q.x, q.y, q.z, q.w, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0]);
        }
        (zero_pose, states)
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let path = args.get(1).map(String::as_str).unwrap_or("../plugin/data/skyrim_character.json");
    unsafe {
        assert!(nm_init_character_file(c(path).as_ptr()) >= 0);
        let json = std::fs::read_to_string(path).unwrap();
        let human = nm_build_from_character(c(&json).as_ptr());
        assert!(!human.is_null());

        let world = nm_world_create();
        nm_world_add_floor(world, 0.0, 0.0, 0.0, 50.0);

        // 1. Standard human
        let (ok1, _, _) = run_balance_case("1. Standard Human 1.0x", human, world, None, None, 90.0);

        // 2. Giant (1.9x height, 1.9^3 = 6.86x mass)
        let giant_lens = [1.9f32; 21];
        let giant = nm_build_scale(human, giant_lens.as_ptr(), 1.9f32.powi(3));
        assert!(!giant.is_null());
        let (ok2, _, _) = run_balance_case("2. Giant 1.9x", giant, world, None, None, 400.0);

        // 3. Short / Child / Goblin (0.55x height, 0.55^3 = 0.166x mass; Froude-matched push = 90 * 0.55^3.5 ≈ 11 Ns)
        let short_lens = [0.55f32; 21];
        let short = nm_build_scale(human, short_lens.as_ptr(), 0.55f32.powi(3));
        assert!(!short.is_null());
        let (ok3, _, _) = run_balance_case("3. Short/Child 0.55x", short, world, None, None, 11.0);

        // 4. Crouched / Sneaking human (hip 35 deg, knee 65 deg, slight forward lean 15 deg)
        let (crouch_zp, crouch_st) = make_crouched_pose(human, 35.0f32.to_radians(), 65.0f32.to_radians(), 15.0f32.to_radians());
        let (ok4, _, _) = run_balance_case("4. Crouched Human", human, world, Some(&crouch_zp), Some(&crouch_st), 50.0);

        // 5. Hunched Falmer-like rig: nm_build_remap + nm_build_turn_limit
        let mut jf = [0.0f32; 21 * 3];
        let mut rf = [0.0f32; 21 * 4];
        for i in 0..21 {
            let (mut p, mut q, mut j) = ([0.0; 3], [0.0; 4], [0.0; 3]);
            nm_build_part_frame(human, i as i32, p.as_mut_ptr(), q.as_mut_ptr());
            nm_build_part_joint(human, i as i32, j.as_mut_ptr());
            // Falmer: ~0.85x scale overall
            jf[i * 3..i * 3 + 3].copy_from_slice(&[j[0] * 0.85, j[1] * 0.85, j[2] * 0.85]);
            rf[i * 4..i * 4 + 4].copy_from_slice(&q);
        }
        let falmer = nm_build_remap(human, jf.as_ptr(), rf.as_ptr(), 0);
        assert!(!falmer.is_null());
        // Verify turn_limit actually shifts the runtime agent joint frame!
        let a_before = nm_agent_create(falmer, [0.0; 3].as_ptr(), 0.0, 0.35);
        let (mut par0, mut piv0, mut frm0) = (0, [0.0; 3], [0.0; 4]);
        nm_agent_get_joint(a_before, 8, &mut par0, piv0.as_mut_ptr(), frm0.as_mut_ptr(), std::ptr::null_mut(), std::ptr::null_mut());
        nm_agent_destroy(a_before);

        // Turn spine/hip limits toward hunched Falmer stance
        let turn_spine = Quat::from_rotation_x(-20.0f32.to_radians());
        for &part in &[7i32, 8, 9, 10] {
            let q = [turn_spine.x, turn_spine.y, turn_spine.z, turn_spine.w];
            assert_eq!(nm_build_turn_limit(falmer, part, q.as_ptr()), 0);
        }
        let a_after = nm_agent_create(falmer, [0.0; 3].as_ptr(), 0.0, 0.35);
        let (mut par1, mut piv1, mut frm1) = (0, [0.0; 3], [0.0; 4]);
        nm_agent_get_joint(a_after, 8, &mut par1, piv1.as_mut_ptr(), frm1.as_mut_ptr(), std::ptr::null_mut(), std::ptr::null_mut());
        nm_agent_destroy(a_after);
        let q0 = Quat::from_xyzw(frm0[0], frm0[1], frm0[2], frm0[3]);
        let q1 = Quat::from_xyzw(frm1[0], frm1[1], frm1[2], frm1[3]);
        let shift_deg = q0.angle_between(q1).to_degrees();
        println!("[turn_limit check        ] spine joint 8 frame shift = {shift_deg:.1} deg (expected ~20.0 deg)");

        let (falmer_zp, falmer_st) = make_crouched_pose(falmer, 30.0f32.to_radians(), 55.0f32.to_radians(), 30.0f32.to_radians());
        let (ok5, _, _) = run_balance_case("5. Hunched Falmer", falmer, world, Some(&falmer_zp), Some(&falmer_st), 50.0);

        // 6. Deep Falmer Hunch (hip 50 deg, knee 85 deg, spine 40 deg — low COM ~0.6m)
        let (deep_zp, deep_st) = make_crouched_pose(falmer, 50.0f32.to_radians(), 85.0f32.to_radians(), 40.0f32.to_radians());
        let (ok6, _, _) = run_balance_case("6. Deep Falmer Hunch", falmer, world, Some(&deep_zp), Some(&deep_st), 45.0);

        println!("SUMMARY: human={ok1} giant={ok2} short={ok3} crouch={ok4} falmer={ok5} deep_falmer={ok6} turn_limit_deg={shift_deg:.1}");

        nm_build_destroy(falmer);
        nm_build_destroy(short);
        nm_build_destroy(giant);
        nm_build_destroy(human);
        nm_world_destroy(world);
    }
}
