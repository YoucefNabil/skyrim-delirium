//! Engine leap benchmark & regression check (zero GTA IV data — uses skyrim_character.json).
//! usage: cargo run --release --example engine_bench -- ../plugin/data/skyrim_character.json

use delirium_physics::*;
use delirium_physics::character::{nm_build_from_character, nm_init_character_file};
use std::ffi::CString;
use std::time::Instant;

fn c(s: &str) -> CString {
    CString::new(s).unwrap()
}

fn add_box_mesh(pos: &mut Vec<[f32; 3]>, tris: &mut Vec<[u32; 3]>, cx: f32, cy: f32, cz: f32, hx: f32, hy: f32, hz: f32) {
    let base = pos.len() as u32;
    let corners = [
        [cx - hx, cy - hy, cz - hz], [cx + hx, cy - hy, cz - hz],
        [cx + hx, cy + hy, cz - hz], [cx - hx, cy + hy, cz - hz],
        [cx - hx, cy - hy, cz + hz], [cx + hx, cy - hy, cz + hz],
        [cx + hx, cy + hy, cz + hz], [cx - hx, cy + hy, cz + hz],
    ];
    pos.extend_from_slice(&corners);
    let faces = [
        [4, 5, 6], [4, 6, 7], // +z
        [0, 2, 1], [0, 3, 2], // -z
        [0, 1, 5], [0, 5, 4], // -y
        [2, 3, 7], [2, 7, 6], // +y
        [1, 2, 6], [1, 6, 5], // +x
        [3, 0, 4], [3, 4, 7], // -x
    ];
    for f in faces {
        tris.push([base + f[0], base + f[1], base + f[2]]);
    }
}

fn build_dense_world(w: *mut NmWorld) -> usize {
    // 3-story gridded floor + walls (~18,000 triangles)
    let mut pos = Vec::new();
    let mut tris = Vec::new();
    let n = 30i32;
    let cell = 0.5f32;
    for &z in &[0.0f32, 3.0, 6.0] {
        for ix in -n..n {
            for iy in -n..n {
                let x = ix as f32 * cell;
                let y = iy as f32 * cell;
                let k = pos.len() as u32;
                pos.extend_from_slice(&[
                    [x, y, z], [x + cell, y, z], [x + cell, y + cell, z], [x, y + cell, z],
                ]);
                tris.push([k, k + 1, k + 2]);
                tris.push([k, k + 2, k + 3]);
            }
        }
    }
    // Some pillars/boxes
    for ix in -2..=2 {
        add_box_mesh(&mut pos, &mut tris, ix as f32 * 3.0, 2.5, 1.5, 0.3, 0.3, 1.5);
    }
    unsafe {
        nm_world_add_mesh(w, pos.as_ptr() as *const f32, pos.len() as i32, tris.as_ptr() as *const u32, tris.len() as i32, std::ptr::null());
    }
    tris.len()
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let path = args.get(1).map(String::as_str).unwrap_or("../plugin/data/skyrim_character.json");
    let dt = 1.0f32 / 60.0;

    unsafe {
        assert!(nm_init_character_file(c(path).as_ptr()) >= 0);
        let json = std::fs::read_to_string(path).unwrap();
        let build = nm_build_from_character(c(&json).as_ptr());
        assert!(!build.is_null());

        // 1. LEAD balance + shot + push (300 steps)
        {
            let w = nm_world_create();
            nm_world_add_floor(w, 0.0, 0.0, 0.0, 50.0);
            let a = nm_agent_create(build, [0.0, 0.0, 0.0].as_ptr(), 0.0, 0.42);
            nm_agent_set_mode(a, NM_MODE_LEAD);
            nm_agent_seed_tasks(a, 12345);
            nm_agent_task_shot(a, w, c("").as_ptr(), 10, [0.0, 0.0, 1.35].as_ptr(), [0.0, 1.0, 0.0].as_ptr(), 150.0);
            nm_agent_apply_push(a, [0.0, 0.0, 1.35].as_ptr(), [0.0, 95.0, 0.0].as_ptr());

            let t0 = Instant::now();
            for _ in 0..300 {
                nm_agent_step(a, w, dt);
            }
            let us = t0.elapsed().as_secs_f64() * 1e6 / 300.0;
            let (mut p, mut v) = ([0.0f32; 3], [0.0f32; 3]);
            nm_agent_get_com(a, p.as_mut_ptr(), v.as_mut_ptr());
            let fallen = nm_agent_has_fallen(a);
            println!("[1] LEAD shot+push (300 steps):  {:7.1} us/step | com=({:.3},{:.3},{:.3}) fallen={}", us, p[0], p[1], p[2], fallen);
            nm_agent_destroy(a);
            nm_world_destroy(w);
        }

        // 2. FOLLOW downed ragdoll (300 steps)
        {
            let w = nm_world_create();
            nm_world_add_floor(w, 0.0, 0.0, 0.0, 50.0);
            let a = nm_agent_create(build, [0.0, 0.0, 0.0].as_ptr(), 0.0, 0.42);
            nm_agent_set_mode(a, NM_MODE_LEAD);
            // drop into a lying pose first
            nm_msg_begin(a, c("catchFall").as_ptr());
            nm_msg_set_bool(a, c("start").as_ptr(), 1);
            nm_msg_send(a, w);
            nm_agent_apply_push(a, [0.0, 0.0, 1.35].as_ptr(), [0.0, 220.0, 0.0].as_ptr());
            for _ in 0..45 {
                nm_agent_step(a, w, dt);
            }
            let n = nm_agent_part_count(a) as usize;
            let mut states = vec![0.0f32; n * 13];
            for k in 0..n {
                let (mut p, mut q, mut v, mut av) = ([0.0; 3], [0.0; 4], [0.0; 3], [0.0; 3]);
                nm_agent_get_part_transform(a, k as i32, p.as_mut_ptr(), q.as_mut_ptr());
                nm_agent_get_part_velocity(a, k as i32, v.as_mut_ptr(), av.as_mut_ptr());
                states[k * 13..k * 13 + 3].copy_from_slice(&p);
                states[k * 13 + 3..k * 13 + 7].copy_from_slice(&q);
                states[k * 13 + 7..k * 13 + 10].copy_from_slice(&v);
                states[k * 13 + 10..k * 13 + 13].copy_from_slice(&av);
            }
            nm_agent_set_mode(a, NM_MODE_FOLLOW);
            nm_msg_begin(a, c("bodyWrithe").as_ptr());
            nm_msg_set_bool(a, c("start").as_ptr(), 1);
            nm_msg_send(a, w);
            nm_msg_begin(a, c("electrocute").as_ptr());
            nm_msg_set_bool(a, c("start").as_ptr(), 1);
            nm_msg_send(a, w);

            let mut accels = vec![0.0f32; n * 3];
            let mut exts = vec![0.0f32; n * 3];
            let mut drives = vec![0.0f32; n * 6];
            let (mut acc_sum, mut ext_sum, mut force_sum) = (0.0f64, 0.0f64, 0.0f64);
            let t0 = Instant::now();
            for _ in 0..300 {
                nm_agent_set_part_states(a, states.as_ptr(), n as i32);
                nm_agent_step(a, w, dt);
                nm_agent_get_joint_accels(a, accels.as_mut_ptr(), n as i32);
                nm_agent_get_part_ext_torques(a, exts.as_mut_ptr(), n as i32);
                nm_agent_get_part_drives(a, drives.as_mut_ptr(), n as i32);
                acc_sum += accels.iter().map(|x| x.abs() as f64).sum::<f64>();
                ext_sum += exts.iter().map(|x| x.abs() as f64).sum::<f64>();
                for k in 0..n {
                    force_sum += (drives[k * 6].abs() + drives[k * 6 + 1].abs() + drives[k * 6 + 2].abs()) as f64;
                }
            }
            let us = t0.elapsed().as_secs_f64() * 1e6 / 300.0;
            println!("[2] FOLLOW writhe+shock (300):   {:7.1} us/step | |accel|={:.0} |ext|={:.0} |drvF|={:.0}", us, acc_sum, ext_sum, force_sum);
            // 2b. FOLLOW with host contacts + push export check
            let host_flags = vec![1u8; n];
            let t1 = Instant::now();
            for _ in 0..300 {
                nm_agent_set_part_states(a, states.as_ptr(), n as i32);
                nm_agent_set_part_contacts(a, host_flags.as_ptr(), n as i32);
                nm_agent_step(a, w, dt);
            }
            let us_hc = t1.elapsed().as_secs_f64() * 1e6 / 300.0;
            // Verify FOLLOW push export works (previously dropped!)
            nm_agent_set_part_states(a, states.as_ptr(), n as i32);
            nm_agent_set_part_contacts(a, host_flags.as_ptr(), n as i32);
            nm_agent_apply_push(a, [0.0, 0.0, 0.2].as_ptr(), [0.0, 100.0, 0.0].as_ptr());
            nm_agent_step(a, w, dt);
            nm_agent_get_part_drives(a, drives.as_mut_ptr(), n as i32);
            let push_f: f32 = (0..n).map(|k| drives[k * 6].abs() + drives[k * 6 + 1].abs() + drives[k * 6 + 2].abs()).sum();
            println!("[2b] FOLLOW + host contacts:     {:7.1} us/step | push_export_F={:.0} N", us_hc, push_f);
            assert!(push_f > 1000.0, "FOLLOW push must export into part drives");
            nm_agent_destroy(a);
            nm_world_destroy(w);
        }

        // 3. Dense 3-story mesh (21,600+ tris) LEAD shot (180 steps)
        {
            let w = nm_world_create();
            let tc = build_dense_world(w);
            let a = nm_agent_create(build, [0.0, 0.0, 0.0].as_ptr(), 0.0, 0.42);
            nm_agent_set_mode(a, NM_MODE_LEAD);
            nm_agent_seed_tasks(a, 12345);
            nm_agent_task_shot(a, w, c("").as_ptr(), 10, [0.0, 0.0, 1.35].as_ptr(), [0.0, 1.0, 0.0].as_ptr(), 150.0);
            nm_agent_apply_push(a, [0.0, 0.0, 1.35].as_ptr(), [0.0, 140.0, 0.0].as_ptr());
            let t0 = Instant::now();
            for _ in 0..180 {
                nm_agent_step(a, w, dt);
            }
            let us = t0.elapsed().as_secs_f64() * 1e6 / 180.0;
            println!("[3] Dense 3-story ({} tris):  {:7.1} us/step", tc, us);
            nm_agent_destroy(a);
            nm_world_destroy(w);
        }

        // 4. Thin 5cm wall tunneling test (15 m/s into wall at y=1.5)
        {
            let w = nm_world_create();
            nm_world_add_floor(w, 0.0, 0.0, 0.0, 20.0);
            // Single thin wall facing -Y at y = 1.5 (height 3m, width 6m)
            let wp: [[f32; 3]; 4] = [[-3.0, 1.5, 0.0], [3.0, 1.5, 0.0], [3.0, 1.5, 3.0], [-3.0, 1.5, 3.0]];
            // outward normal facing -Y: (1->0)x(2->0) -> wait: (p1-p0)=(6,0,0), (p2-p0)=(6,0,3), (6,0,0)x(6,0,3)=(0,-18,0) => -Y!
            let wt: [[u32; 3]; 2] = [[0, 1, 2], [0, 2, 3]];
            nm_world_add_mesh(w, wp.as_ptr() as *const f32, 4, wt.as_ptr() as *const u32, 2, std::ptr::null());
            let a = nm_agent_create(build, [0.0, 0.0, 0.0].as_ptr(), 0.0, 0.42);
            nm_agent_set_mode(a, NM_MODE_LEAD);
            nm_agent_add_velocity(a, [0.0, 15.0, 1.0].as_ptr());
            let mut max_y = 0.0f32;
            for _ in 0..40 {
                nm_agent_step(a, w, dt);
                let mut p = [0.0f32; 3];
                for k in 0..nm_agent_part_count(a) {
                    nm_agent_get_part_transform(a, k, p.as_mut_ptr(), std::ptr::null_mut());
                    if p[1] > max_y { max_y = p[1]; }
                }
            }
            println!("[4] Thin wall @y=1.5 (15 m/s):   max part y={:.3} (tunneled={})", max_y, max_y > 1.6);
            nm_agent_destroy(a);
            nm_world_destroy(w);
        }

        // 4b. Extreme 35 m/s into thin wall + solid box wall + streaming mesh test
        {
            let w = nm_world_create();
            nm_world_add_floor(w, 0.0, 0.0, 0.0, 20.0);
            let wp: [[f32; 3]; 4] = [[-3.0, 1.5, 0.0], [3.0, 1.5, 0.0], [3.0, 1.5, 3.0], [-3.0, 1.5, 3.0]];
            let wt: [[u32; 3]; 2] = [[0, 1, 2], [0, 2, 3]];
            assert_eq!(nm_world_set_mesh(w, 42, wp.as_ptr() as *const f32, 4, wt.as_ptr() as *const u32, 2, std::ptr::null()), 0);
            let count_with = nm_world_triangle_count(w);
            let a = nm_agent_create(build, [0.0, 0.0, 0.0].as_ptr(), 0.0, 0.42);
            nm_agent_set_mode(a, NM_MODE_LEAD);
            nm_agent_add_velocity(a, [0.0, 35.0, 0.5].as_ptr());
            let mut max_y = 0.0f32;
            for _ in 0..30 {
                nm_agent_step(a, w, dt);
                let mut p = [0.0f32; 3];
                for k in 0..nm_agent_part_count(a) {
                    nm_agent_get_part_transform(a, k, p.as_mut_ptr(), std::ptr::null_mut());
                    if p[1] > max_y { max_y = p[1]; }
                }
            }
            assert_eq!(nm_world_remove_mesh(w, 42), 0);
            let count_after = nm_world_triangle_count(w);
            assert_eq!(count_with - count_after, 2);
            // Solid box wall via nm_world_set_walls
            let wall: [f32; 10] = [0.0, 1.6, 1.5, 0.0, 0.0, 0.0, 1.0, 3.0, 0.1, 1.5];
            assert_eq!(nm_world_set_walls(w, wall.as_ptr(), 1), 0);
            let b = nm_agent_create(build, [0.0, 0.0, 0.0].as_ptr(), 0.0, 0.42);
            nm_agent_set_mode(b, NM_MODE_LEAD);
            nm_agent_add_velocity(b, [0.0, 35.0, 0.5].as_ptr());
            let mut max_y_box = 0.0f32;
            for _ in 0..30 {
                nm_agent_step(b, w, dt);
                let mut p = [0.0f32; 3];
                for k in 0..nm_agent_part_count(b) {
                    nm_agent_get_part_transform(b, k, p.as_mut_ptr(), std::ptr::null_mut());
                    if p[1] > max_y_box { max_y_box = p[1]; }
                }
            }
            println!("[4b] 35 m/s thin tri / box wall: tri max_y={:.3} | box max_y={:.3} | stream_rm_ok=true", max_y, max_y_box);
            assert!(max_y < 1.65, "thin triangle wall anti-tunnel failed: {max_y}");
            assert!(max_y_box < 1.65, "solid box wall anti-tunnel failed: {max_y_box}");
            nm_agent_destroy(a);
            nm_agent_destroy(b);
            nm_world_destroy(w);
        }

        // 5. extras.outbox test: teeter on ledge -> push past edge -> should activate highFall / headLook
        {
            let w = nm_world_create();
            // floor only for y <= 0.4, drop-off past y = 0.4
            let fp: [[f32; 3]; 4] = [[-5.0, -5.0, 5.0], [5.0, -5.0, 5.0], [5.0, 0.4, 5.0], [-5.0, 0.4, 5.0]];
            let ft: [[u32; 3]; 2] = [[0, 1, 2], [0, 2, 3]];
            nm_world_add_mesh(w, fp.as_ptr() as *const f32, 4, ft.as_ptr() as *const u32, 2, std::ptr::null());
            nm_world_add_floor(w, 0.0, 0.0, 0.0, 20.0);
            let a = nm_agent_create(build, [0.0, 0.1, 5.0].as_ptr(), 0.0, 0.42);
            nm_agent_set_mode(a, NM_MODE_LEAD);
            nm_msg_begin(a, c("bodyBalance").as_ptr());
            nm_msg_set_bool(a, c("start").as_ptr(), 1);
            nm_msg_send(a, w);
            nm_msg_begin(a, c("teeter").as_ptr());
            nm_msg_set_bool(a, c("start").as_ptr(), 1);
            nm_msg_set_vec3(a, c("edgeLeft").as_ptr(), [-2.0, 0.4, 5.0].as_ptr());
            nm_msg_set_vec3(a, c("edgeRight").as_ptr(), [2.0, 0.4, 5.0].as_ptr());
            nm_msg_set_bool(a, c("callHighFall").as_ptr(), 1);
            nm_msg_send(a, w);
            nm_agent_apply_push(a, [0.0, 0.1, 6.2].as_ptr(), [0.0, 160.0, 0.0].as_ptr());
            let mut saw_hf = false;
            let mut saw_cf = false;
            for _ in 0..90 {
                nm_agent_step(a, w, dt);
                if nm_agent_is_catching_fall(a) != 0 { saw_cf = true; }
                if nm_agent_is_high_falling(a) != 0 { saw_hf = true; }
                let fc = nm_agent_feedback_count(a);
                let mut buf = [0u8; 64];
                for fi in 0..fc {
                    let (mut slot, mut val) = (0, 0.0);
                    nm_agent_feedback_get(a, fi, buf.as_mut_ptr() as *mut _, 64, &mut slot, &mut val);
                    let name = std::ffi::CStr::from_ptr(buf.as_ptr() as *const _).to_string_lossy();
                    if name.contains("highFall") { saw_hf = true; }
                }
            }
            println!("[5] extras.outbox (teeter->hf):  saw_highFall={} saw_catchFall={} (msgs={})", saw_hf, saw_cf, nm_message_count());
            nm_agent_destroy(a);
            nm_world_destroy(w);
        }

        // 6. Multi-agent group (6 LEAD agents, 120 steps)
        {
            let w = nm_world_create();
            nm_world_add_floor(w, 0.0, 0.0, 0.0, 50.0);
            let g = nm_group_create();
            let mut agents: Vec<*mut NmAgent> = (0..6).map(|i| {
                let x = (i % 3) as f32 * 0.9;
                let y = (i / 3) as f32 * 0.9;
                let a = nm_agent_create(build, [x, y, 0.0].as_ptr(), 0.0, 0.1 * (i + 1) as f32);
                nm_agent_set_mode(a, NM_MODE_LEAD);
                nm_agent_seed_tasks(a, 100 + i as u32);
                nm_agent_task_shot(a, w, c("").as_ptr(), 10, [x, y, 1.35].as_ptr(), [0.0, 1.0, 0.0].as_ptr(), 150.0);
                nm_agent_apply_push(a, [x, y, 1.35].as_ptr(), [0.0, 110.0, 0.0].as_ptr());
                a
            }).collect();
            let t0 = Instant::now();
            for _ in 0..120 {
                nm_group_step(g, w, agents.as_mut_ptr(), agents.len() as i32, dt);
            }
            let ms = t0.elapsed().as_secs_f64() * 1e3 / 120.0;
            println!("[6] Group 6 LEAD agents (120):   {:7.2} ms/frame", ms);
            for a in agents { nm_agent_destroy(a); }
            nm_group_destroy(g);
            nm_world_destroy(w);
        }

        nm_build_destroy(build);
    }
}
