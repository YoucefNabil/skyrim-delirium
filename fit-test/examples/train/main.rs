//! Balance helper trainer: evolution strategies (antithetic pairs, rank-shaped, Adam; Delirium's delirium-room learn.rs
//! loop) on a small network that steers the balancer (delirium-sdk helper.rs), on our own character in Delirium
//! physics. Scenes: the game-like sweep (recorded combat stances t1-t4 with standing legs and level feet, as the plugin
//! runs her) with pushes, shots, channelled spells or no hit, on flat or rough ground. Every score is against today's
//! balancer in the same scene. Saves every 10 generations and resumes from its files.
//!
//! usage: train <character.json> <rig.txt> <tracks dir (t1.txt..)> <out prefix> [generations]
//!        train ... <out prefix> --eval [net.helper]   (one evaluation, no training; BRAIN=<.art or .json> to compare brains)
//! env: THREADS (default 8), HOURS (stop after), PAIRS (48), SCENES (12 per pair), SIGMA (0.03), LR (0.01)
//! files: <out>.helper (network, for the game), <out>.state (resume), <out>.report.csv, <out>.helper.live (playroom)

use delirium_physics::helper::{self, Net, ACT, HIDDEN1, HIDDEN2, OBS};
use delirium_physics::*;
use glam::{Quat, Vec3};
use std::ffi::CString;
use std::io::Write;
use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};

const DT: f32 = 1.0 / 60.0;
const SETTLE: usize = 30;
const STEPS: usize = 240;
const T: f32 = STEPS as f32 * DT;
const HEAD: usize = 12;
const LIVE: usize = 8;
const TERRAINS_ROUGH: usize = 40;
const TERRAINS_STAIRS: usize = 22;
const TERRAINS_ICE: usize = 18;
const OFF: f32 = 4.0;

fn c(s: &str) -> CString {
    CString::new(s).unwrap()
}

#[derive(Clone, Copy)]
enum V {
    F(f32),
    B(bool),
    S(&'static str),
    D([f32; 3]),
}
use V::{B, D, F, S};
type Msg = (&'static str, Vec<(&'static str, V)>);

unsafe fn send(g: *mut NmAgent, w: *mut NmWorld, m: &Msg) {
    unsafe {
        nm_msg_begin(g, c(m.0).as_ptr());
        for (k, v) in &m.1 {
            let k = c(k);
            match *v {
                F(x) => nm_msg_set_float(g, k.as_ptr(), x),
                B(x) => nm_msg_set_bool(g, k.as_ptr(), x as i32),
                S(x) => nm_msg_set_string(g, k.as_ptr(), c(x).as_ptr()),
                D(x) => nm_msg_set_vec3(g, k.as_ptr(), x.as_ptr()),
            };
        }
        nm_msg_send(g, w);
    }
}

#[derive(Clone)]
struct Rng(u64);
impl Rng {
    fn u(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }
    fn f(&mut self) -> f32 {
        (self.u() >> 40) as f32 / (1u64 << 24) as f32
    }
    fn range(&mut self, a: f32, b: f32) -> f32 {
        a + (b - a) * self.f()
    }
    fn pick(&mut self, n: usize) -> usize {
        ((self.f() * n as f32) as usize).min(n - 1)
    }
    fn n(&mut self) -> f32 {
        let (a, b) = (self.f().max(1e-7), self.f());
        (-2.0 * a.ln()).sqrt() * (std::f32::consts::TAU * b).cos()
    }
}

// ---------- ground ----------

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum TerrainKind {
    Flat,
    Rough,
    Stairs,
    Ice,
}
const TERRAIN_KINDS: [&str; 4] = ["flat", "rough", "stairs", "ice"];

#[derive(Clone, Copy, Debug)]
enum Ground {
    Flat,
    Slope { tan: f32, dir: f32, mat: u8 },
    Bumps { amp: f32, k: [(f32, f32, f32); 3], mat: u8 },
    Step { h: f32, at: f32, dir: f32 },
    Rocks { seed: u64, n: usize, mat: u8 },
    SlopeBumps { tan: f32, dir: f32, amp: f32, k: [(f32, f32, f32); 3], mat: u8 },
    Stairs { riser: f32, tread: f32, at: f32, dir: f32, mat: u8 },
    Ice { tan: f32, dir: f32 },
}

impl Ground {
    fn random_rough(r: &mut Rng) -> Ground {
        let wave = |r: &mut Rng| -> [(f32, f32, f32); 3] {
            std::array::from_fn(|_| (r.range(0.0, std::f32::consts::TAU), std::f32::consts::TAU / r.range(0.8, 1.6), r.range(0.0, std::f32::consts::TAU)))
        };
        let mat = |r: &mut Rng| match r.pick(5) {
            0 | 1 => 2u8, // snow
            2 => 4u8,     // grass/dirt
            _ => 0u8,     // stone
        };
        match r.pick(5) {
            0 => Ground::Slope { tan: r.range(4f32, 26.0).to_radians().tan(), dir: r.range(0.0, std::f32::consts::TAU), mat: mat(r) },
            1 => Ground::Bumps { amp: r.range(0.015, 0.055), k: wave(r), mat: mat(r) },
            2 => Ground::Step { h: r.range(0.08, 0.24) * if r.f() < 0.5 { 1.0 } else { -1.0 }, at: r.range(-0.15, 0.65), dir: r.range(0.0, std::f32::consts::TAU) },
            3 => Ground::Rocks { seed: r.u() | 1, n: 25 + r.pick(40), mat: mat(r) },
            _ => Ground::SlopeBumps { tan: r.range(4f32, 18.0).to_radians().tan(), dir: r.range(0.0, std::f32::consts::TAU), amp: r.range(0.012, 0.035), k: wave(r), mat: mat(r) },
        }
    }

    fn random_stairs(r: &mut Rng) -> Ground {
        // Starts either on landing near steps (at > 0) or already mid-staircase (at < 0)
        Ground::Stairs {
            riser: r.range(0.13, 0.22) * if r.f() < 0.5 { 1.0 } else { -1.0 },
            tread: r.range(0.28, 0.38),
            at: r.range(-0.75, 0.45),
            dir: r.range(0.0, std::f32::consts::TAU),
            mat: if r.f() < 0.3 { 2u8 } else { 0u8 },
        }
    }

    fn random_ice(r: &mut Rng) -> Ground {
        Ground::Ice {
            tan: if r.f() < 0.55 { 0.0 } else { r.range(2f32, 8.0).to_radians().tan() },
            dir: r.range(0.0, std::f32::consts::TAU),
        }
    }

    fn kind(&self) -> TerrainKind {
        match *self {
            Ground::Flat => TerrainKind::Flat,
            Ground::Stairs { .. } => TerrainKind::Stairs,
            Ground::Ice { .. } => TerrainKind::Ice,
            _ => TerrainKind::Rough,
        }
    }

    fn mat(&self) -> u8 {
        match *self {
            Ground::Slope { mat, .. } | Ground::Bumps { mat, .. } | Ground::Rocks { mat, .. } | Ground::SlopeBumps { mat, .. } | Ground::Stairs { mat, .. } => mat,
            Ground::Ice { .. } => 1,
            _ => 0,
        }
    }

    /// height in world space: the terrain sits in the middle of one 8 m collision cell (lookups scan a whole cell)
    fn h(&self, x: f32, y: f32) -> f32 {
        self.local(x - OFF, y - OFF)
    }

    fn local(&self, x: f32, y: f32) -> f32 {
        let along = |d: f32| x * d.cos() + y * d.sin();
        let waves = |amp: f32, k: &[(f32, f32, f32); 3]| k.iter().map(|&(d, n, p)| (along(d) * n + p).sin()).sum::<f32>() * amp / 3.0;
        match *self {
            Ground::Flat => 0.0,
            Ground::Slope { tan, dir, .. } | Ground::Ice { tan, dir } => tan * along(dir),
            Ground::Bumps { amp, ref k, .. } => waves(amp, k),
            Ground::Step { h, at, dir } => h * ((along(dir) - at) / 0.02).clamp(0.0, 1.0),
            Ground::Stairs { riser, tread, at, dir, .. } => {
                let s = along(dir) - at;
                if s <= 0.0 {
                    0.0
                } else {
                    let mut h = 0.0;
                    for k in 0..6 {
                        let start = k as f32 * tread;
                        h += riser * ((s - start) / 0.02).clamp(0.0, 1.0);
                    }
                    h
                }
            }
            Ground::Rocks { seed, n, .. } => rocks(seed, n).into_iter().fold(0.0f32, |z, (cx, cy, rad, ht)| {
                let d = ((x - cx).powi(2) + (y - cy).powi(2)).sqrt() / rad;
                if d < 1.0 { z.max(ht * (1.0 - d * d).sqrt()) } else { z }
            }),
            Ground::SlopeBumps { tan, dir, amp, ref k, .. } => tan * along(dir) + waves(amp, k),
        }
    }

    /// The collision mesh, with as few triangles as the shape needs.
    unsafe fn world(&self) -> *mut NmWorld {
        unsafe {
            let w = nm_world_create();
            let (mut p, mut t): (Vec<[f32; 3]>, Vec<u32>) = (vec![], vec![]);
            // a grid in a frame turned to `dir`, with its lines at `us` (along dir) and `vs`, heights from the shape
            let mut grid = |dir: f32, us: &[f32], vs: &[f32]| {
                let (c, sn) = (dir.cos(), dir.sin());
                let k = p.len() as u32;
                for &v in vs {
                    for &u in us {
                        let (x, y) = (u * c - v * sn, u * sn + v * c);
                        p.push([x + OFF, y + OFF, self.local(x, y)]);
                    }
                }
                let n = us.len() as u32;
                for j in 0..vs.len() as u32 - 1 {
                    for i in 0..n - 1 {
                        let a = k + j * n + i;
                        t.extend([a, a + 1, a + n + 1, a, a + n + 1, a + n]);
                    }
                }
            };
            let span = |step: f32| -> Vec<f32> { (0..=(6.0 / step).round() as usize).map(|i| -3.0 + i as f32 * step).collect() };
            match *self {
                Ground::Flat => {
                    nm_world_add_floor(w, OFF, OFF, 0.0, 50.0);
                }
                Ground::Slope { dir, .. } | Ground::Ice { dir, .. } => grid(dir, &span(1.0), &span(1.0)),
                Ground::Step { at, dir, .. } => grid(dir, &[-3.0, at, at + 0.02, 3.0], &[-3.0, 3.0]),
                Ground::Stairs { tread, at, dir, .. } => {
                    let mut us = vec![-3.0];
                    for k in 0..6 {
                        let u = at + k as f32 * tread;
                        us.push(u);
                        us.push(u + 0.02);
                    }
                    us.push(3.5);
                    grid(dir, &us, &[-3.0, 3.0]);
                }
                Ground::Bumps { .. } | Ground::SlopeBumps { .. } => grid(0.0, &span(0.2), &span(0.2)),
                Ground::Rocks { seed, n, .. } => {
                    grid(0.0, &[-4.0, 4.0], &[-4.0, 4.0]);
                    // each rock a low dome: a top, a ring at 70 % of its radius, a ring just under the floor
                    for (cx, cy, rad, ht) in rocks(seed, n) {
                        let k = p.len() as u32;
                        p.push([cx + OFF, cy + OFF, ht]);
                        for (r, z) in [(0.7 * rad, 0.71 * ht), (rad, -0.01)] {
                            for i in 0..8 {
                                let a = i as f32 * std::f32::consts::TAU / 8.0;
                                p.push([cx + OFF + r * a.cos(), cy + OFF + r * a.sin(), z]);
                            }
                        }
                        for i in 0..8u32 {
                            let j = (i + 1) % 8;
                            t.extend([k, k + 1 + i, k + 1 + j]);
                            t.extend([k + 1 + i, k + 9 + i, k + 9 + j, k + 1 + i, k + 9 + j, k + 1 + j]);
                        }
                    }
                }
            }
            if !t.is_empty() {
                let flat: Vec<f32> = p.iter().flatten().copied().collect();
                let mats = vec![self.mat(); t.len() / 3];
                assert_eq!(nm_world_add_mesh(w, flat.as_ptr(), p.len() as i32, t.as_ptr(), (t.len() / 3) as i32, mats.as_ptr()), 0);
            }
            w
        }
    }
}

fn rocks(seed: u64, n: usize) -> Vec<(f32, f32, f32, f32)> {
    let mut r = Rng(seed);
    (0..n).map(|_| (r.range(-2.0, 2.0), r.range(-2.0, 2.0), r.range(0.12, 0.3), r.range(0.03, 0.1))).collect()
}

// ---------- stance tracks (sweep.rs STANCE_TRACK with LEGS=rest and FLAT_FEET, as the plugin stands her) ----------

struct Track {
    yaw: f32,
    frames: Vec<(f32, Vec<f32>)>,
}

fn track(file: &str, rig: &str, rest: &[f32]) -> Track {
    let txt = std::fs::read_to_string(file).unwrap();
    let mut lines = txt.lines();
    let head: Vec<f32> = lines.next().unwrap().split(' ').filter_map(|x| x.parse().ok()).collect();
    let (heading, scale) = (head[0], head[1]);
    let rig_yaw: f32 = std::fs::read_to_string(rig).unwrap().lines().next().unwrap()[4..].trim().parse().unwrap();
    let mut frames: Vec<(f32, Vec<f32>)> = lines
        .map(|l| l.split(' ').filter(|x| !x.is_empty()).map(|x| x.parse::<f32>().unwrap()).collect::<Vec<f32>>())
        .filter(|v| v.len() == 1 + 21 * 7)
        .map(|v| (v[0], v[1..].to_vec()))
        .collect();
    assert!(!frames.is_empty(), "no frames in {file}");
    let (t0, x0, y0) = (frames[0].0, frames[0].1[0], frames[0].1[1]);
    for (t, tf) in &mut frames {
        *t -= t0;
        for i in 0..21 {
            tf[i * 7] = (tf[i * 7] - x0) / scale;
            tf[i * 7 + 1] = (tf[i * 7 + 1] - y0) / scale;
            tf[i * 7 + 2] /= scale;
        }
    }
    const PARENT: [usize; 21] = [0, 0, 1, 2, 0, 4, 5, 0, 7, 8, 9, 10, 11, 10, 13, 14, 15, 10, 17, 18, 19];
    let get = |tf: &[f32], i: usize| (Vec3::from_slice(&tf[i * 7..]), Quat::from_slice(&tf[i * 7 + 3..]).normalize());
    for (_, tf) in frames.iter_mut() {
        let src = tf.clone();
        for i in 1..21 {
            let from: &[f32] = if (1..=6).contains(&i) { rest } else { &src };
            let (p, r) = get(from, i);
            let (pp, pr) = get(from, PARENT[i]);
            let (qp, qr) = get(tf, PARENT[i]);
            let (np, nr) = (qp + qr * (pr.inverse() * (p - pp)), qr * (pr.inverse() * r));
            tf[i * 7..i * 7 + 3].copy_from_slice(&np.to_array());
            tf[i * 7 + 3..i * 7 + 7].copy_from_slice(&nr.to_array());
        }
        let dz = rest[3 * 7 + 2].min(rest[6 * 7 + 2]) - tf[3 * 7 + 2].min(tf[6 * 7 + 2]);
        for i in 0..21 {
            tf[i * 7 + 2] += dz;
        }
        for i in [3usize, 6] {
            let r = Quat::from_slice(&tf[i * 7 + 3..]).normalize();
            let flat = (Quat::from_rotation_arc((r * Vec3::Y).normalize(), Vec3::Z) * r).normalize();
            tf[i * 7 + 3..i * 7 + 7].copy_from_slice(&flat.to_array());
        }
    }
    Track { yaw: heading.cos().atan2(heading.sin()) - rig_yaw, frames }
}

// ---------- scenes ----------

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Family {
    Push,
    Shot,
    Channel,
    Idle,
}
const FAMILIES: [&str; 4] = ["push", "shot", "channel", "idle"];

#[derive(Clone, Copy, Debug)]
struct Scene {
    family: Family,
    track: usize,
    ground: usize,
    seed: u64,
}

impl Scene {
    fn random(r: &mut Rng, tracks: usize, n_rough: usize, n_stairs: usize, n_ice: usize) -> Scene {
        let x = r.f();
        let family = if x < 0.30 { Family::Push } else if x < 0.60 { Family::Shot } else if x < 0.85 { Family::Channel } else { Family::Idle };
        let t = r.f();
        let ground = if t < 0.25 {
            0
        } else if t < 0.60 {
            1 + r.pick(n_rough)
        } else if t < 0.82 {
            1 + n_rough + r.pick(n_stairs)
        } else {
            1 + n_rough + n_stairs + r.pick(n_ice)
        };
        Scene { family, track: r.pick(tracks), ground, seed: r.u() | 1 }
    }
}

// the plugin's channel reactions (engine.cpp StartBurn / StartShock / StartChill), standing
fn channel(r: &mut Rng, away: [f32; 3]) -> (usize, Vec<Msg>) {
    match r.pick(3) {
        0 => (helper::HIT_BURN, vec![
            ("bodyWrithe", vec![("start", B(true)), ("mask", S("ub")), ("armStiffness", F(12.0)), ("armDamping", F(0.5)),
                ("armPeriod", F(r.range(0.4, 0.6))), ("armAmplitude", F(r.range(1.5, 2.0))), ("elbowAmplitude", F(1.5)),
                ("backStiffness", F(11.0)), ("backDamping", F(0.6)), ("backPeriod", F(r.range(0.8, 1.2))), ("backAmplitude", F(r.range(0.8, 1.2)))]),
            ("leanInDirection", vec![("start", B(true)), ("applyAsForce", B(false)), ("dir", D(away)), ("leanAmount", F(r.range(0.2, 0.35)))]),
        ]),
        1 => (helper::HIT_SHOCK, vec![("electrocute", vec![("start", B(true)), ("stunMag", F(r.range(0.45, 0.55))), ("stunInterval", F(0.07)),
            ("largeMult", F(3.0)), ("largeMinTime", F(0.2)), ("largeMaxTime", F(0.45)), ("directionRandomness", F(0.6))])]),
        _ => (helper::HIT_CHILL, vec![
            ("bodyFoetal", vec![("start", B(true)), ("mask", S("ub")), ("stiffness", F(7.0)), ("dampingFactor", F(1.6)), ("asymmetry", F(0.3))]),
            ("electrocute", vec![("start", B(true)), ("leftLeg", B(false)), ("rightLeg", B(false)), ("stunMag", F(0.06)), ("stunInterval", F(0.05)),
                ("largeMult", F(1.0)), ("directionRandomness", F(0.3))]),
            ("configureBalance", vec![("stepClampScale", F(0.5)), ("stepHeight", F(0.05))]),
        ]),
    }
}

/// What one try measured. Smoothness only on the pelvis and legs; the guards on the upper body.
#[derive(Clone, Copy, Debug, Default)]
struct Metrics {
    fell: bool,
    t_fall: f32,
    steps: u32,
    /// legs and pelvis: mean change of acceleration per frame (linear, and knee / ankle relative spin)
    jerk: f32,
    /// feet on the ground: mean sliding speed
    slide: f32,
    /// upper body spin against the pelvis (channel guard: the shock twitch)
    ub: f32,
    /// peak head spin in the first 0.3 s (shot guard: the head snap)
    snap: f32,
    /// standing posture after 0.5 s: pelvis height over the ground, knee bend, horizontal COM offset from feet
    pelvis_h: f32,
    knee: f32,
    com_off: f32,
    standing_frames: u32,
}

struct Ctx {
    build: *mut NmBuild,
    worlds: Vec<*mut NmWorld>,
    grounds: Vec<Ground>,
    tracks: Vec<Track>,
}
unsafe impl Send for Ctx {}
unsafe impl Sync for Ctx {}

unsafe fn parts(g: *mut NmAgent) -> [f32; 147] {
    let mut f = [0.0f32; 147];
    unsafe { nm_agent_get_part_transforms(g, f.as_mut_ptr(), 21) };
    f
}

unsafe fn vel(g: *mut NmAgent, i: usize) -> (Vec3, Vec3) {
    let (mut v, mut w) = ([0.0f32; 3], [0.0f32; 3]);
    unsafe { nm_agent_get_part_velocity(g, i as i32, v.as_mut_ptr(), w.as_mut_ptr()) };
    (Vec3::from_array(v), Vec3::from_array(w))
}

/// One try. `net`: the helper (None: today's balancer). `obs`: collects what the helper would see (for its input
/// scaling). `rec`: every step's part transforms (the playroom's live view).
fn run(ctx: &Ctx, s: &Scene, net: Option<Arc<Net>>, mut obs: Option<&mut Vec<[f32; OBS]>>, mut rec: Option<&mut Vec<Vec<[f32; 7]>>>) -> Metrics {
    let mut r = Rng(s.seed);
    let ground = &ctx.grounds[s.ground];
    let w = ctx.worlds[s.ground];
    let tr = &ctx.tracks[s.track];
    unsafe {
        // the pose stands on this ground: lifted so neither foot is under it
        let f0 = &tr.frames[0].1;
        let lift = [3usize, 6].iter().map(|&k| ground.local(f0[k * 7], f0[k * 7 + 1])).fold(f32::MIN, f32::max);
        let shift = |tf: &[f32]| -> Vec<f32> { tf.iter().enumerate().map(|(i, &x)| match i % 7 { 0 | 1 => x + OFF, 2 => x + lift, _ => x }).collect() };
        let start = shift(f0);
        let g = nm_agent_create(ctx.build, [OFF, OFF, 0.0f32].as_ptr(), tr.yaw, r.f());
        nm_agent_set_mode(g, NM_MODE_LEAD);
        nm_agent_seed_tasks(g, (s.seed >> 32) as u32 | 1);
        for i in 0..21 {
            let p = &start[i * 7..];
            nm_agent_set_part_state(g, i as i32, p.as_ptr(), p[3..].as_ptr(), [0.0f32; 3].as_ptr(), [0.0f32; 3].as_ptr());
        }
        assert_eq!(nm_agent_set_zero_pose(g, start.as_ptr(), 21), 0);
        if let Some(n) = net.clone() {
            attach_helper(&mut *g, Some(n));
        }
        send(g, w, &("bodyBalance", vec![("start", B(true))]));
        for _ in 0..SETTLE {
            nm_agent_step(g, w, DT);
        }
        let angle = r.range(0.0, std::f32::consts::TAU);
        let dir = [angle.cos(), angle.sin(), 0.0];
        let pos = |i: usize| -> [f32; 3] {
            let mut p = [0.0f32; 3];
            nm_agent_get_part_transform(g, i as i32, p.as_mut_ptr(), std::ptr::null_mut());
            p
        };
        let mut hit = helper::HIT_NONE;
        match s.family {
            Family::Push => {
                let part = [0, 7, 10, 12][r.pick(4)];
                let mag = r.range(30.0, 280.0);
                nm_agent_apply_push(g, pos(part).as_ptr(), [dir[0] * mag, dir[1] * mag, 0.0].as_ptr());
                hit = helper::HIT_PUSH;
            }
            Family::Shot => {
                let part = [7, 8, 10, 12, 14, 1][r.pick(6)];
                let mag = r.range(40.0, 220.0);
                let p = pos(part);
                nm_agent_task_shot(g, w, std::ptr::null(), part as i32, p.as_ptr(), [-dir[0], -dir[1], 0.0].as_ptr(), 198.0);
                nm_agent_apply_push(g, p.as_ptr(), [dir[0] * mag, dir[1] * mag, 0.0].as_ptr());
                hit = helper::HIT_SHOT;
            }
            Family::Channel => {
                let (kind, msgs) = channel(&mut r, [-dir[0], -dir[1], 0.0]);
                for m in &msgs {
                    send(g, w, m);
                }
                hit = kind;
            }
            Family::Idle => {}
        }
        if hit != helper::HIT_NONE {
            nm_agent_helper_hit(g, hit as i32);
        }
        let mut m = Metrics::default();
        let (mut fi, mut was) = (0usize, 0);
        let mut prev_v = [Vec3::ZERO; 11];
        let mut prev_a = [Vec3::ZERO; 11];
        let (mut jerk_n, mut slide_n, mut ub_n) = (0u32, 0u32, 0u32);
        for k in 0..STEPS {
            while fi + 1 < tr.frames.len() && tr.frames[fi + 1].0 <= k as f32 * DT {
                fi += 1;
            }
            nm_agent_set_zero_pose(g, shift(&tr.frames[fi].1).as_ptr(), 21);
            if let Some(o) = obs.as_mut().filter(|_| k % 2 == 0) {
                o.push(helper_observe(&*g, &*w));
            }
            nm_agent_step(g, w, DT);
            let st = nm_agent_balance_stepping(g);
            if st > 0 && st != was {
                m.steps += 1;
            }
            was = st.max(0);
            let tf = parts(g);
            if let Some(rec) = rec.as_mut() {
                rec.push((0..21).map(|i| std::array::from_fn(|j| tf[i * 7 + j])).collect());
            }
            let at = |i: usize| Vec3::new(tf[i * 7], tf[i * 7 + 1], tf[i * 7 + 2]);
            let head = at(HEAD);
            if !head.is_finite() {
                (m.fell, m.t_fall) = (true, k as f32 * DT);
                m.jerk = f32::MAX;
                break;
            }
            let t = k as f32 * DT;
            if !m.fell && nm_agent_has_fallen(g) != 0 {
                (m.fell, m.t_fall) = (true, t);
            }
            if m.fell {
                if rec.is_none() {
                    break;
                }
                continue;
            }
            // pelvis + legs linear, then knee and ankle relative spin
            let v: Vec<(Vec3, Vec3)> = (0..21).map(|i| vel(g, i)).collect();
            let mut cur = [Vec3::ZERO; 11];
            for i in 0..7 {
                cur[i] = v[i].0;
            }
            (cur[7], cur[8], cur[9], cur[10]) = (v[2].1 - v[1].1, v[5].1 - v[4].1, v[3].1 - v[2].1, v[6].1 - v[5].1);
            let a: [Vec3; 11] = std::array::from_fn(|i| (cur[i] - prev_v[i]) / DT);
            if k >= 2 {
                m.jerk += (0..11).map(|i| (a[i] - prev_a[i]).length() * if i < 7 { 1.0 } else { 0.1 }).sum::<f32>() * DT;
                jerk_n += 1;
            }
            (prev_v, prev_a) = (cur, a);
            for (foot, shin) in [(3usize, 2usize), (6, 5)] {
                if nm_agent_get_part_contact(g, foot as i32) != 0 && nm_agent_get_part_contact(g, shin as i32) == 0 {
                    m.slide += v[foot].0.truncate().length();
                    slide_n += 1;
                }
            }
            if t < 2.0 {
                m.ub += (7..21).map(|i| (v[i].1 - v[0].1).length()).sum::<f32>() / 14.0;
                ub_n += 1;
            }
            if t < 0.3 {
                m.snap = m.snap.max(v[HEAD].1.length());
            }
            if t >= 0.5 {
                let p = at(0);
                let bend = |hip: usize, knee: usize, ankle: usize| {
                    let (u, l) = (at(knee) - at(hip), at(ankle) - at(knee));
                    u.angle_between(l)
                };
                m.pelvis_h += p.z - ground.h(p.x, p.y);
                m.knee += (bend(1, 2, 3) + bend(4, 5, 6)) * 0.5;
                let feet = (at(3) + at(6)) * 0.5;
                m.com_off += (p - feet).truncate().length();
                m.standing_frames += 1;
            }
        }
        if m.jerk != f32::MAX {
            m.jerk /= jerk_n.max(1) as f32;
        }
        m.slide /= slide_n.max(1) as f32;
        m.ub /= ub_n.max(1) as f32;
        if m.standing_frames > 0 {
            m.pelvis_h /= m.standing_frames as f32;
            m.knee /= m.standing_frames as f32;
            m.com_off /= m.standing_frames as f32;
        }
        if !m.fell {
            m.t_fall = T;
        }
        nm_agent_destroy(g);
        m
    }
}

/// Two-sided smooth score against today's balancer in the same scene (avoids a sharp local max at w = 0).
fn score(s: &Scene, m: &Metrics, b: &Metrics) -> f32 {
    let mut r = 8.0 * (!m.fell) as u8 as f32 + 4.0 * (m.t_fall / T).min(1.0);
    if !m.fell && m.standing_frames > 15 {
        r += 1.0 * (1.0 - (m.com_off / 0.35).clamp(0.0, 1.0));
    }
    if !m.jerk.is_finite() || m.jerk >= f32::MAX {
        r -= 4.0;
    } else if !m.fell && !b.fell && b.jerk > 1e-4 {
        r += 2.0 * (1.0 - m.jerk / b.jerk).clamp(-1.0, 0.5);
    }
    if !m.fell && !b.fell && b.slide > 1e-4 {
        r += 1.2 * (1.0 - m.slide / b.slide).clamp(-1.0, 0.5);
    }
    if !m.fell {
        r -= 0.25 * (m.steps as f32 - b.steps as f32 - 2.0).clamp(0.0, 6.0);
    }
    if m.standing_frames > 30 && b.standing_frames > 30 {
        let ph = (m.pelvis_h - b.pelvis_h) / 0.12;
        let kn = (m.knee - b.knee) / 0.30;
        r -= 2.5 * (ph * ph).min(1.5);
        r -= 2.0 * (kn * kn).min(1.5);
    }
    match s.family {
        Family::Channel => r -= 4.0 * ((0.85 - m.ub / b.ub.max(1e-4)) / 0.85).clamp(0.0, 1.0),
        Family::Shot => r -= 4.0 * ((0.85 - m.snap / b.snap.max(1e-4)) / 0.85).clamp(0.0, 1.0),
        _ => {}
    }
    r
}

// ---------- parallel runs ----------

fn threads() -> usize {
    std::env::var("THREADS").ok().and_then(|s| s.parse().ok()).unwrap_or(12).max(1)
}

/// runs f(job) for every job on the worker threads, results in job order
fn par<R: Send + Default + Clone>(jobs: usize, f: impl Fn(usize) -> R + Sync) -> Vec<R> {
    let next = AtomicUsize::new(0);
    let out = std::sync::Mutex::new(vec![R::default(); jobs]);
    std::thread::scope(|sc| {
        for _ in 0..threads().min(jobs.max(1)) {
            sc.spawn(|| loop {
                let j = next.fetch_add(1, Ordering::Relaxed);
                if j >= jobs {
                    break;
                }
                let r = f(j);
                out.lock().unwrap()[j] = r;
            });
        }
    });
    out.into_inner().unwrap()
}

// ---------- evaluation set and report ----------

/// Builds a fixed terrain suite: 1 flat + n_rough + n_stairs + n_ice worlds.
unsafe fn build_grounds(seed: u64, n_rough: usize, n_stairs: usize, n_ice: usize) -> (Vec<Ground>, Vec<*mut NmWorld>) {
    let mut r = Rng(seed);
    let mut grounds = Vec::with_capacity(1 + n_rough + n_stairs + n_ice);
    grounds.push(Ground::Flat);
    for _ in 0..n_rough {
        grounds.push(Ground::random_rough(&mut r));
    }
    for _ in 0..n_stairs {
        grounds.push(Ground::random_stairs(&mut r));
    }
    for _ in 0..n_ice {
        grounds.push(Ground::random_ice(&mut r));
    }
    let worlds = grounds.iter().map(|g| unsafe { g.world() }).collect();
    (grounds, worlds)
}

/// Fixed evaluation set balanced across Flat / Rough / Stairs / Ice for every hit family.
fn eval_set(seed: u64, tracks: usize, n_rough: usize, n_stairs: usize, n_ice: usize, per_bucket: usize, idle_per_bucket: usize) -> Vec<Scene> {
    let mut r = Rng(seed);
    let mut v = vec![];
    for family in [Family::Push, Family::Shot, Family::Channel, Family::Idle] {
        let n = if family == Family::Idle { idle_per_bucket } else { per_bucket };
        for bucket in 0..4 {
            for _ in 0..n {
                let ground = match bucket {
                    0 => 0,
                    1 => 1 + r.pick(n_rough),
                    2 => 1 + n_rough + r.pick(n_stairs),
                    _ => 1 + n_rough + n_stairs + r.pick(n_ice),
                };
                v.push(Scene { family, track: r.pick(tracks), ground, seed: r.u() | 1 });
            }
        }
    }
    v
}

struct Summary {
    line: String,
    csv: String,
}

fn summarise(grounds: &[Ground], set: &[Scene], m: &[Metrics], base: &[Metrics]) -> Summary {
    let (mut line, mut csv) = (String::new(), String::new());
    let bucket_stats = |k: &[usize]| -> (f32, f32, f32, f32, f32, f32, f32) {
        let n = k.len().max(1) as f32;
        let fall = |ms: &[Metrics]| 100.0 * k.iter().filter(|&&i| ms[i].fell).count() as f32 / n;
        let surv = |ms: &[Metrics]| k.iter().map(|&i| ms[i].t_fall).sum::<f32>() / n;
        let both: Vec<usize> = k.iter().copied().filter(|&i| m[i].jerk.is_finite() && base[i].jerk > 0.0 && m[i].jerk < f32::MAX).collect();
        let jr = both.iter().map(|&i| m[i].jerk / base[i].jerk).sum::<f32>() / both.len().max(1) as f32;
        let steps = |ms: &[Metrics]| k.iter().map(|&i| ms[i].steps as f32).sum::<f32>() / n;
        (fall(m), fall(base), surv(m), surv(base), jr, steps(m), steps(base))
    };
    // Per-terrain aggregate (Flat / Rough / Stairs / Ice) across all hit families
    line += "  by terrain:\n";
    for (ti, tk) in [TerrainKind::Flat, TerrainKind::Rough, TerrainKind::Stairs, TerrainKind::Ice].iter().enumerate() {
        let k: Vec<usize> = (0..set.len()).filter(|&i| grounds[set[i].ground].kind() == *tk && set[i].family != Family::Idle).collect();
        let (fm, fb, sm, sb, jr, stm, stb) = bucket_stats(&k);
        line += &format!("    {:<6} {fm:4.1}%({fb:4.1}%) surv {sm:.2}({sb:.2}) jerk x{jr:.2} steps {stm:.1}({stb:.1})\n", TERRAIN_KINDS[ti]);
        csv += &format!(",{fm:.1},{fb:.1},{sm:.3},{jr:.3}");
    }
    // Per-family (flat vs varied)
    for (fi, family) in [Family::Push, Family::Shot, Family::Channel, Family::Idle].iter().enumerate() {
        for varied in [false, true] {
            let k: Vec<usize> = (0..set.len()).filter(|&i| set[i].family == *family && (set[i].ground != 0) == varied).collect();
            let (fm, fb, sm, sb, jr, stm, stb) = bucket_stats(&k);
            let tag = format!("{}{}", FAMILIES[fi], if varied { "/varied" } else { "" });
            line += &format!("  {tag:<14} {fm:4.1}%({fb:4.1}%) surv {sm:.2}({sb:.2}) jerk x{jr:.2} steps {stm:.1}({stb:.1})\n");
            csv += &format!(",{fm:.1},{fb:.1},{sm:.3},{jr:.3},{stm:.2}");
        }
    }
    let guard = |fam: Family, f: fn(&Metrics) -> f32| {
        let k: Vec<usize> = (0..set.len()).filter(|&i| set[i].family == fam && !m[i].fell && !base[i].fell).collect();
        k.iter().map(|&i| f(&m[i]) / f(&base[i]).max(1e-4)).sum::<f32>() / k.len().max(1) as f32
    };
    let (ub, snap) = (guard(Family::Channel, |x| x.ub), guard(Family::Shot, |x| x.snap));
    line += &format!("  guards: shock/burn/chill twitch x{ub:.2}, shot head snap x{snap:.2} (keep near 1)");
    csv += &format!(",{ub:.3},{snap:.3}");
    Summary { line, csv }
}

fn report_header() -> String {
    let mut h = "generation,hours,score,lr_scale,sigma_scale".to_string();
    for t in TERRAIN_KINDS {
        h += &format!(",{t}_fall,{t}_fall_base,{t}_surv,{t}_jerk_ratio");
    }
    for f in FAMILIES {
        for g in ["flat", "varied"] {
            h += &format!(",{f}_{g}_fall,{f}_{g}_fall_base,{f}_{g}_surv,{f}_{g}_jerk_ratio,{f}_{g}_steps");
        }
    }
    h + ",twitch_ratio,snap_ratio"
}

// ---------- checkpoints ----------

const STATE_MAGIC: &[u8; 4] = b"NMS2";

struct TrainState {
    g: usize,
    drops: usize,
    since_best: usize,
    best_eval: f32,
    lr_scale: f32,
    sigma_scale: f32,
    rng: u64,
    hours: f64,
    m1: Vec<f32>,
    m2: Vec<f32>,
}

fn save_state(path: &str, st: &TrainState) {
    let mut b = STATE_MAGIC.to_vec();
    b.extend((st.g as u64).to_le_bytes());
    b.extend((st.drops as u32).to_le_bytes());
    b.extend((st.since_best as u32).to_le_bytes());
    b.extend(st.best_eval.to_le_bytes());
    b.extend(st.lr_scale.to_le_bytes());
    b.extend(st.sigma_scale.to_le_bytes());
    b.extend(st.rng.to_le_bytes());
    b.extend(st.hours.to_le_bytes());
    b.extend(st.m1.iter().chain(&st.m2).flat_map(|x| x.to_le_bytes()));
    let tmp = format!("{path}.tmp");
    if std::fs::write(&tmp, b).is_ok() {
        let _ = std::fs::rename(&tmp, path);
    }
}

fn load_state(path: &str, n: usize) -> Option<TrainState> {
    let b = std::fs::read(path).ok()?;
    if b.len() != 48 + 8 * n || &b[..4] != STATE_MAGIC {
        return None;
    }
    let g = u64::from_le_bytes(b[4..12].try_into().ok()?) as usize;
    let drops = u32::from_le_bytes(b[12..16].try_into().ok()?) as usize;
    let since_best = u32::from_le_bytes(b[16..20].try_into().ok()?) as usize;
    let best_eval = f32::from_le_bytes(b[20..24].try_into().ok()?);
    let lr_scale = f32::from_le_bytes(b[24..28].try_into().ok()?);
    let sigma_scale = f32::from_le_bytes(b[28..32].try_into().ok()?);
    let rng = u64::from_le_bytes(b[32..40].try_into().ok()?);
    let hours = f64::from_le_bytes(b[40..48].try_into().ok()?);
    let f: Vec<f32> = b[48..].chunks_exact(4).map(|c| f32::from_le_bytes(c.try_into().unwrap())).collect();
    Some(TrainState { g, drops, since_best, best_eval, lr_scale, sigma_scale, rng, hours, m1: f[..n].to_vec(), m2: f[n..].to_vec() })
}

/// the playroom's live file (delirium-room learn.rs format): a generation's tries side by side
fn save_live(path: &str, generation: usize, scores: &[f32], tries: &[Vec<Vec<[f32; 7]>>]) {
    let steps = tries.iter().map(|t| t.len()).min().unwrap_or(0);
    let mut b: Vec<u8> = [generation, tries.len(), steps, 21].iter().flat_map(|&x| (x as u32).to_le_bytes()).collect();
    b.extend(scores.iter().flat_map(|x| x.to_le_bytes()));
    for t in tries {
        for f in t.iter().take(steps) {
            b.extend(f.iter().flatten().flat_map(|x| x.to_le_bytes()));
        }
    }
    let tmp = format!("{path}.tmp");
    if std::fs::write(&tmp, b).is_ok() {
        let _ = std::fs::rename(&tmp, path);
    }
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    assert!(a.len() >= 5, "usage: train <character.json> <rig.txt> <tracks dir> <out prefix> [generations | --eval [net]]");
    let (character, rig, dir, out) = (&a[1], &a[2], &a[3], &a[4]);
    let eval_only = a.get(5).is_some_and(|s| s == "--eval");
    let gens: usize = if eval_only { 0 } else { a.get(5).and_then(|s| s.parse().ok()).unwrap_or(1_000_000) };
    let (net_path, best_path, state_path, report_path, holdout_path) =
        (format!("{out}.helper"), format!("{out}.best.helper"), format!("{out}.state"), format!("{out}.report.csv"), format!("{out}.holdout.txt"));
    let env = |n: &str, d: f32| std::env::var(n).ok().and_then(|s| s.parse().ok()).unwrap_or(d);
    let (pairs, per, base_sigma, base_lr) = (env("PAIRS", 48.0) as usize, env("SCENES", 32.0) as usize, env("SIGMA", 0.02), env("LR", 0.003));
    let (patience, max_drops, min_delta) = (env("PATIENCE", 60.0) as usize, env("DROPS", 2.0) as usize, env("MIN_DELTA", 0.015));
    let hours_max = env("HOURS", 2.0) as f64;

    let ctx = unsafe {
        let brain = std::env::var("BRAIN").unwrap_or(character.clone());
        let ok = if brain.ends_with(".json") { character::nm_init_character_file(c(&brain).as_ptr()) } else { nm_init(c(&brain).as_ptr()) };
        assert!(ok >= 0, "brain {brain}");
        // Skyrim surface materials (exact 1:1 match with Engine::Init)
        nm_set_surface(0, 1.00, 0.10);
        nm_set_surface(1, 0.28, 0.14);
        nm_set_surface(2, 0.65, 0.04);
        nm_set_surface(3, 0.35, 0.06);
        nm_set_surface(4, 1.25, 0.04);
        nm_set_surface(5, 0.78, 0.22);
        // the plugin's [Hits] iMaxSteps=10
        nm_set_task_param(c("NMShot_Standing").as_ptr(), c("*").as_ptr(), c("shotMaxSteps").as_ptr(), 10.0);
        let body_txt = std::fs::read_to_string(character).unwrap();
        let build = character::nm_build_from_character(c(&body_txt).as_ptr());
        assert!(!build.is_null());
        let j: serde_json::Value = serde_json::from_str(&body_txt).unwrap();
        let rest: Vec<f32> = (0..21).flat_map(|k| {
            let f = &j["build"][k]["frame"];
            let g = |n: &str, i: usize| f[n][i].as_f64().unwrap() as f32;
            [g("pos", 0), g("pos", 1), g("pos", 2), g("rot", 0), g("rot", 1), g("rot", 2), g("rot", 3)]
        }).collect();
        let mut tracks = vec![];
        for k in 1.. {
            let p = format!("{dir}/t{k}.txt");
            if !std::path::Path::new(&p).exists() {
                break;
            }
            tracks.push(track(&p, rig, &rest));
        }
        assert!(!tracks.is_empty(), "no t1.txt in {dir}");
        let (grounds, worlds) = build_grounds(0x6A09_E667_F3BC_C909, TERRAINS_ROUGH, TERRAINS_STAIRS, TERRAINS_ICE);
        Ctx { build, worlds, grounds, tracks }
    };
    let set = eval_set(0xE7A1_5EED_0000_0001, ctx.tracks.len(), TERRAINS_ROUGH, TERRAINS_STAIRS, TERRAINS_ICE, 35, 5);
    let t0 = std::time::Instant::now();
    let base: Vec<Metrics> = par(set.len(), |i| {
        let t = std::time::Instant::now();
        let m = run(&ctx, &set[i], None, None, None);
        if std::env::var("TIMING").is_ok() {
            eprintln!("time {} {:.1}", set[i].ground != 0, t.elapsed().as_secs_f32() * 1000.0);
        }
        m
    });
    println!("train: {} stance tracks, {} grounds (1 flat + {TERRAINS_ROUGH} rough + {TERRAINS_STAIRS} stairs + {TERRAINS_ICE} ice), {} threads; eval {} scenes in {:.1} s",
        ctx.tracks.len(), ctx.grounds.len(), threads(), set.len(), t0.elapsed().as_secs_f32());

    if a.get(5).is_some_and(|s| s == "--show") {
        // side by side for the viewer: scenes where the helper changed the outcome, and some where both stood
        let (np, jp) = (a.get(6).expect("--show <net> <out.json>"), a.get(7).expect("--show <net> <out.json>"));
        let net = Arc::new(Net::load(np).unwrap_or_else(|| panic!("{np}: not a helper network")));
        let m: Vec<Metrics> = par(set.len(), |i| run(&ctx, &set[i], Some(net.clone()), None, None));
        let pick = |want: fn(&Metrics, &Metrics) -> bool, n: usize| -> Vec<usize> {
            let mut v: Vec<usize> = (0..set.len()).filter(|&i| want(&m[i], &base[i])).collect();
            // spread over families and grounds
            v.sort_by_key(|&i| (i * 7919) % 101);
            v.truncate(n);
            v
        };
        let mut chosen: Vec<(usize, &str)> = vec![];
        chosen.extend(pick(|h, b| b.fell && !h.fell, 6).into_iter().map(|i| (i, "helper stayed up, today fell")));
        chosen.extend(pick(|h, b| !b.fell && h.fell, 3).into_iter().map(|i| (i, "today stayed up, helper fell")));
        chosen.extend(pick(|h, b| !b.fell && !h.fell && b.steps > 0, 5).into_iter().map(|i| (i, "both stayed up")));
        let mut js = String::from("{\"parents\":[0,0,1,2,0,4,5,0,7,8,9,10,11,10,13,14,15,10,17,18,19],\"dt\":0.016667,\"scenes\":[");
        for (n, &(i, why)) in chosen.iter().enumerate() {
            let s = &set[i];
            let mut tries = vec![];
            for h in [None, Some(net.clone())] {
                let mut rec = vec![];
                let mt = run(&ctx, s, h, None, Some(&mut rec));
                let frames: Vec<String> = rec.iter().map(|f| {
                    let v: Vec<String> = f.iter().flat_map(|p| [p[0] - OFF, p[1] - OFF, p[2]]).map(|x| format!("{:.3}", x)).collect();
                    format!("[{}]", v.join(","))
                }).collect();
                tries.push(format!("{{\"fell\":{},\"t_fall\":{:.2},\"steps\":{},\"jerk\":{:.1},\"frames\":[{}]}}", mt.fell, mt.t_fall, mt.steps, mt.jerk, frames.join(",")));
            }
            let g = &ctx.grounds[s.ground];
            let hs: Vec<String> = (0..31).flat_map(|j| (0..31).map(move |k| (j, k))).map(|(j, k)| format!("{:.3}", g.local(-3.0 + k as f32 * 0.2, -3.0 + j as f32 * 0.2))).collect();
            js += &format!("{}{{\"family\":\"{}\",\"ground\":\"{:?}\",\"why\":\"{why}\",\"terrain\":[{}],\"today\":{},\"helper\":{}}}",
                if n > 0 { "," } else { "" }, FAMILIES[s.family as usize], g, hs.join(","), tries[0], tries[1]);
        }
        js += "]}";
        std::fs::write(jp, js).unwrap();
        println!("show: {} scenes -> {jp}", chosen.len());
        return;
    }

    if eval_only {
        let net = a.get(6).map(|p| Arc::new(if p == "zero" { Net::zero() } else { Net::load(p).unwrap_or_else(|| panic!("{p}: not a helper network")) }));
        let m: Vec<Metrics> = match &net {
            Some(n) => par(set.len(), |i| run(&ctx, &set[i], Some(n.clone()), None, None)),
            None => base.clone(),
        };
        let s = summarise(&ctx.grounds, &set, &m, &base);
        println!("{}: falls % (today's balancer)\n{}", a.get(6).map_or("today's balancer", |s| s.as_str()), s.line);
        let mut f = std::fs::File::create(format!("{out}.eval.csv")).unwrap();
        writeln!(f, "{}", report_header()).unwrap();
        writeln!(f, "0,0,0,1,1{}", s.csv).unwrap();
        return;
    }

    // the network: resumed, or new with its input scaling from today's balancer and a zero last layer (= today's)
    let mut net = Net::load(&net_path).unwrap_or_else(|| {
        let mut o: Vec<Vec<[f32; OBS]>> = par(96, |i| {
            let mut v = vec![];
            run(&ctx, &set[(i * 7) % set.len()], Some(Arc::new(Net::zero())), Some(&mut v), None);
            v
        });
        let all: Vec<[f32; OBS]> = o.drain(..).flatten().collect();
        let mut n = Net::zero();
        for k in 0..OBS {
            let mean = all.iter().map(|x| x[k]).sum::<f32>() / all.len() as f32;
            let var = all.iter().map(|x| (x[k] - mean).powi(2)).sum::<f32>() / all.len() as f32;
            (n.mean[k], n.std[k]) = (mean, var.sqrt().max(0.05));
        }
        let mut r = Rng(0xB7E1_5162_8AED_2A6B);
        let mut o = 0;
        for l in 0..2 {
            let (fan, m) = (n.sizes[l], n.sizes[l + 1]);
            for i in 0..fan * m {
                n.w[o + i] = r.n() / (fan as f32).sqrt();
            }
            o += fan * m + m;
        }
        println!("train: new network {OBS} -> {HIDDEN1} -> {HIDDEN2} -> {ACT}, input scaling from {} samples", all.len());
        n
    });
    let np = net.w.len();
    let today_eval: f32 = (0..set.len()).map(|i| score(&set[i], &base[i], &base[i])).sum::<f32>() / set.len() as f32;
    let mut st = load_state(&state_path, np).unwrap_or(TrainState {
        g: 0,
        drops: 0,
        since_best: 0,
        best_eval: today_eval,
        lr_scale: 1.0,
        sigma_scale: 1.0,
        rng: 0x243F_6A88_85A3_08D3,
        hours: 0.0,
        m1: vec![0.0; np],
        m2: vec![0.0; np],
    });
    if st.g > 0 {
        println!("train: resuming at gen {} ({:.2} h, drops {}/{max_drops}, since_best {}/{patience}, best {:.3})",
            st.g, st.hours, st.drops, st.since_best, st.best_eval);
    }
    if !std::path::Path::new(&report_path).exists() {
        let mut f = std::fs::File::create(&report_path).unwrap();
        writeln!(f, "{}", report_header()).unwrap();
    }
    let hours0 = st.hours;
    let g0 = st.g;
    let mut adam_t = 0i32;
    println!("train: {np} weights, {pairs} pairs x {per} scenes/gen, sigma {base_sigma}, lr {base_lr}, patience {patience} x {max_drops} drops (min_delta {min_delta}), cap {hours_max:.2} h, baseline eval {today_eval:.3}");
    let start = std::time::Instant::now();
    let tracks = ctx.tracks.len();
    for g in g0..gens {
        let tg = std::time::Instant::now();
        let sigma = base_sigma * st.sigma_scale;
        let lr = base_lr * st.lr_scale;
        let mut r = Rng(st.rng);
        let scenes: Vec<Scene> = (0..per).map(|_| Scene::random(&mut r, tracks, TERRAINS_ROUGH, TERRAINS_STAIRS, TERRAINS_ICE)).collect();
        let seeds: Vec<u64> = (0..pairs).map(|_| r.u() | 1).collect();
        st.rng = r.0;
        let noise = |s: u64| {
            let mut r = Rng(s);
            (0..np).map(|_| r.n()).collect::<Vec<f32>>()
        };
        let b: Vec<Metrics> = par(per, |i| run(&ctx, &scenes[i], None, None, None));
        let nets: Vec<Arc<Net>> = (0..2 * pairs).map(|k| {
            let (e, sign) = (noise(seeds[k / 2]), if k % 2 == 0 { 1.0 } else { -1.0 });
            Arc::new(Net { w: net.w.iter().zip(&e).map(|(w, e)| w + sign * sigma * e).collect(), sizes: net.sizes, mean: net.mean.clone(), std: net.std.clone() })
        }).collect();
        let live = std::sync::Mutex::new(vec![Vec::new(); LIVE]);
        let res: Vec<f32> = par(2 * pairs * per, |j| {
            let (k, i) = (j / per, j % per);
            let mut rec = (k < LIVE && i == 0).then(Vec::new);
            let m = run(&ctx, &scenes[i], Some(nets[k].clone()), None, rec.as_mut());
            if let Some(rec) = rec {
                live.lock().unwrap()[k] = rec;
            }
            score(&scenes[i], &m, &b[i])
        });
        let ret: Vec<f32> = (0..2 * pairs).map(|k| res[k * per..(k + 1) * per].iter().sum::<f32>() / per as f32).collect();
        let mut order: Vec<usize> = (0..ret.len()).collect();
        order.sort_by(|&x, &y| ret[x].total_cmp(&ret[y]));
        let mut rank = vec![0.0f32; ret.len()];
        for (pos, &i) in order.iter().enumerate() {
            rank[i] = pos as f32 / (ret.len() - 1) as f32 - 0.5;
        }
        let mut grad = vec![0.0f32; np];
        for k in 0..pairs {
            let (d, e) = (rank[2 * k] - rank[2 * k + 1], noise(seeds[k]));
            for (gi, ei) in grad.iter_mut().zip(e) {
                *gi += d * ei / (2.0 * pairs as f32 * sigma);
            }
        }
        adam_t += 1;
        for i in 0..np {
            let gi = grad[i] - 0.001 * net.w[i];
            st.m1[i] = 0.9 * st.m1[i] + 0.1 * gi;
            st.m2[i] = 0.999 * st.m2[i] + 0.001 * gi * gi;
            net.w[i] += lr * (st.m1[i] / (1.0 - 0.9f32.powi(adam_t))) / ((st.m2[i] / (1.0 - 0.999f32.powi(adam_t))).sqrt() + 1e-8);
        }
        let today = (0..per).map(|i| score(&scenes[i], &b[i], &b[i])).sum::<f32>() / per as f32;
        let mean = ret.iter().sum::<f32>() / ret.len() as f32;
        let best = ret.iter().copied().fold(f32::MIN, f32::max);
        st.hours = hours0 + start.elapsed().as_secs_f64() / 3600.0;
        st.g = g + 1;
        println!("generation {g:5}  mean {mean:.3}  best {best:.3}  today's {today:.3}  (lr {lr:.5}, sig {sigma:.4})  {:.1} s", tg.elapsed().as_secs_f32());
        save_live(&format!("{net_path}.live"), g, &ret[..LIVE], &live.into_inner().unwrap());
        let time_cap = st.hours >= hours_max;
        let mut plateau = false;
        if g % 10 == 9 || g + 1 == gens || time_cap {
            let shared = Arc::new(Net { w: net.w.clone(), sizes: net.sizes, mean: net.mean.clone(), std: net.std.clone() });
            let m: Vec<Metrics> = par(set.len(), |i| run(&ctx, &set[i], Some(shared.clone()), None, None));
            let sc = (0..set.len()).map(|i| score(&set[i], &m[i], &base[i])).sum::<f32>() / set.len() as f32;
            let s = summarise(&ctx.grounds, &set, &m, &base);
            let is_best = sc > st.best_eval;
            let meaningful = sc > st.best_eval + min_delta;
            if is_best {
                st.best_eval = sc;
                net.save(&best_path).expect("saving best network");
            }
            if meaningful {
                st.since_best = 0;
            } else {
                st.since_best += 10;
            }
            println!("  evaluation: score {sc:.3} (today's {today_eval:.3}, delta {:+.3}, best {:.3}, flat {}/{patience}){}\n{}",
                sc - today_eval, st.best_eval, st.since_best, if is_best { " *** NEW BEST ***" } else { "" }, s.line);
            let mut f = std::fs::OpenOptions::new().append(true).open(&report_path).unwrap();
            writeln!(f, "{},{:.3},{sc:.4},{:.4},{:.4}{}", g + 1, st.hours, st.lr_scale, st.sigma_scale, s.csv).unwrap();
            net.save(&net_path).expect("saving the network");
            if st.since_best >= patience && !time_cap {
                if st.drops < max_drops {
                    st.drops += 1;
                    st.since_best = 0;
                    st.lr_scale *= 0.5;
                    st.sigma_scale *= 0.75;
                    st.m1.fill(0.0);
                    st.m2.fill(0.0);
                    adam_t = 0;
                    if let Some(best_net) = Net::load(&best_path) {
                        net.w = best_net.w;
                    }
                    println!("  *** ANNEAL drop {}/{max_drops}: reloaded best ({:.3}), lr -> {:.5}, sigma -> {:.4} ***",
                        st.drops, st.best_eval, base_lr * st.lr_scale, base_sigma * st.sigma_scale);
                } else {
                    println!("  *** PLATEAU reached at gen {} ({:.2} h): best eval {:.3} (delta {:+.3}) ***",
                        g + 1, st.hours, st.best_eval, st.best_eval - today_eval);
                    plateau = true;
                }
            }
            save_state(&state_path, &st);
            println!("  saved {net_path}{}", if is_best { format!(" + {best_path}") } else { String::new() });
        }
        if plateau || time_cap {
            if time_cap && !plateau {
                println!("train: {hours_max:.2} h cap reached, stopping");
            }
            break;
        }
    }

    // Final generalization check on brand-new unseen terrains & unseen hit seeds
    let winner_path = if std::path::Path::new(&best_path).exists() { &best_path } else { &net_path };
    if let Some(winner) = Net::load(winner_path) {
        let winner = Arc::new(winner);
        let (h_rough, h_stairs, h_ice) = (18usize, 12usize, 10usize);
        let (h_grounds, h_worlds) = unsafe { build_grounds(0x510E_527F_9B05_688C, h_rough, h_stairs, h_ice) };
        let h_ctx = Ctx { build: ctx.build, worlds: h_worlds, grounds: h_grounds, tracks: ctx.tracks };
        let h_set = eval_set(0x517C_C1B7_2722_0A95u64, h_ctx.tracks.len(), h_rough, h_stairs, h_ice, 25, 5);
        let h_base: Vec<Metrics> = par(h_set.len(), |i| run(&h_ctx, &h_set[i], None, None, None));
        let h_m: Vec<Metrics> = par(h_set.len(), |i| run(&h_ctx, &h_set[i], Some(winner.clone()), None, None));
        let h_today: f32 = (0..h_set.len()).map(|i| score(&h_set[i], &h_base[i], &h_base[i])).sum::<f32>() / h_set.len() as f32;
        let h_score: f32 = (0..h_set.len()).map(|i| score(&h_set[i], &h_m[i], &h_base[i])).sum::<f32>() / h_set.len() as f32;
        let h_sum = summarise(&h_ctx.grounds, &h_set, &h_m, &h_base);
        let verdict = format!("HOLDOUT ({} unseen scenes, 40 unseen worlds): {winner_path}\n  score {h_score:.3} vs today's {h_today:.3} (delta {:+.3})\n{}\n",
            h_set.len(), h_score - h_today, h_sum.line);
        println!("\n{verdict}");
        let _ = std::fs::write(&holdout_path, &verdict);
        if h_score <= h_today {
            eprintln!("holdout did not beat baseline (delta {:+.3}); skipping auto-deploy", h_score - h_today);
            std::process::exit(2);
        }
    }
}
