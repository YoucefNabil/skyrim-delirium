//! Offline check of the death styles (reactions/deathstyle.cpp) on the fitted Skyrim body, Delirium leading as when
//! she is pinned: the killing blow (shot task at 150, from the front), then each style's behaviours. Prints a timeline:
//! pelvis and head height, how far she went, which way she lies.
//!
//! usage: cargo run --release --example deaths -- <character.json> <character.json> [style]

use delirium_physics::*;
use std::ffi::CString;

const DT: f32 = 1.0 / 60.0;
const CHEST: i32 = 10;
const HEAD: i32 = 12;

fn c(s: &str) -> CString {
    CString::new(s).unwrap()
}

unsafe fn pos(g: *mut NmAgent, i: i32) -> [f32; 3] {
    let mut p = [0.0f32; 3];
    unsafe { nm_agent_get_part_transform(g, i, p.as_mut_ptr(), std::ptr::null_mut()) };
    p
}

unsafe fn send(g: *mut NmAgent, w: *mut NmWorld, name: &str, f: &[(&str, f32)], b: &[(&str, bool)], v: &[(&str, [f32; 3])]) {
    unsafe {
        nm_msg_begin(g, c(name).as_ptr());
        for (k, x) in f {
            nm_msg_set_float(g, c(k).as_ptr(), *x);
        }
        for (k, x) in b {
            nm_msg_set_bool(g, c(k).as_ptr(), *x as i32);
        }
        for (k, x) in v {
            nm_msg_set_vec3(g, c(k).as_ptr(), x.as_ptr());
        }
        if nm_msg_send(g, w) < 0 {
            println!("  {name}: send failed");
        }
    }
}

// face down -1, on her back 1, on a side 0 (front = side x spine, as injuredOnGround reads it)
unsafe fn lying(g: *mut NmAgent) -> (&'static str, f32) {
    unsafe {
        let (l, r, p, n) = (pos(g, 13), pos(g, 17), pos(g, 0), pos(g, 11));
        let side = [l[0] - r[0], l[1] - r[1], l[2] - r[2]];
        let sp = [n[0] - p[0], n[1] - p[1], n[2] - p[2]];
        let f = [side[1] * sp[2] - side[2] * sp[1], side[2] * sp[0] - side[0] * sp[2], side[0] * sp[1] - side[1] * sp[0]];
        let len = (f[0] * f[0] + f[1] * f[1] + f[2] * f[2]).sqrt().max(1e-6);
        let z = f[2] / len;
        let s_len = (sp[0] * sp[0] + sp[1] * sp[1] + sp[2] * sp[2]).sqrt().max(1e-6);
        if sp[2] / s_len > 0.7 { ("upright", z) } else if z < -0.5 { ("face down", z) } else if z > 0.5 { ("on her back", z) } else { ("on a side", z) }
    }
}

unsafe fn run(build: *const NmBuild, style: &str) {
    unsafe {
        // a world of its own: one carried over from the run before changes how she moves
        let w = nm_world_create();
        nm_world_add_floor(w, 0.0, 0.0, 0.0, 50.0);
        let g = nm_agent_create(build, [0.0f32; 3].as_ptr(), 0.0, 0.3);
        nm_agent_set_mode(g, NM_MODE_LEAD);
        send(g, w, "bodyBalance", &[], &[("start", true)], &[]);
        let dir = [0.0f32, -1.0, 0.0]; // the blow travels along -y: the killer stands at +y, she faces him
        let hit = 30;
        let p0 = pos(g, 0);
        println!("== {style}");
        let mut down_at: Option<i32> = None;
        let mut crawl = 0; // 0 not yet, 1 crawling, 2 slower, 3 done
        let mut crawl_from = [0.0f32; 3];
        let mut crawl_at = 0;
        let mut prev_shin = [[0.0f32; 3]; 2];
        let mut knee_path = 0.0f32;
        let mut knee_hold_start = [0.0f32; 2];
        let mut knee_min_z = f32::INFINITY;
        let mut knee_max_z = 0.0f32;
        let mut pelv_hold_min_z = f32::INFINITY;
        let mut pelv_hold_max_z = 0.0f32;
        let mut crawl_prev_p = [0.0f32; 3];
        let mut crawl_spd_min = f32::INFINITY;
        let mut crawl_spd_max = 0.0f32;
        let mut crawl_pz_sum = 0.0f32;
        let mut crawl_cz_sum = 0.0f32;
        let mut crawl_hz_min = f32::INFINITY;
        let mut crawl_frames = 0u32;
        for f in 0..(60 * 12) {
            let t = (f - hit) as f32 * DT;
            if f == hit {
                let chest = pos(g, CHEST);
                let health = if style == "flop" { 0.0 } else { 150.0 };
                nm_agent_task_shot(g, w, std::ptr::null(), CHEST, chest.as_ptr(), dir.as_ptr(), health);
                nm_agent_apply_push(g, chest.as_ptr(), [0.0, -40.0, 0.0].as_ptr());
                if let Some(l) = style.strip_prefix("lean") {
                    let (amt, side): (f32, bool) = (l.trim_end_matches('s').parse::<f32>().unwrap_or(15.0) / 100.0, l.ends_with('s'));
                    let d = if side { [0.7f32, -0.7, 0.0] } else { dir };
                    send(g, w, "leanInDirection", &[("leanAmount", amt)], &[], &[("dir", d)]);
                }
            }
            let collapse_at = match style { "fight" => 1.2, "crawl" => 0.6, s if s.starts_with("lean") => 4.0, _ => -1.0 };
            if f > hit && (t - collapse_at).abs() < DT * 0.5 {
                send(g, w, "stayUpright", &[], &[("start", false)], &[]);
                send(g, w, "shotRelax", &[("relaxPeriod", 1.2)], &[], &[]);
                if style == "crawl" {
                    send(g, w, "leanInDirection", &[("leanAmount", 0.4)], &[], &[("dir", [0.0, 1.0, 0.0])]);
                    let chest = pos(g, CHEST);
                    nm_agent_apply_push(g, chest.as_ptr(), [0.0, 25.0, 0.0].as_ptr());
                }
                println!("  {t:5.2} s collapse");
            }
            if style.starts_with("knees") && f == hit + 30 {
                send(g, w, "stopAllBehaviours", &[], &[], &[]);
                let fall = if style == "kneesL" { [1.0f32, 0.0, 0.0] } else { [0.0f32; 3] };
                let sit = if style == "knees0" { 0.0 } else { 0.3 };
                send(g, w, "kneel", &[("holdTime", 2.0), ("sit", sit), ("slump", 0.4)], &[("start", true)], &[("fallDirection", fall)]);
                println!("  {t:5.2} s kneel (sit={sit})");
            }
            nm_agent_step(g, w, DT);
            let (pz, hz) = (pos(g, 0)[2], pos(g, HEAD)[2]);
            if style.starts_with("knees") && f >= hit + 90 && f <= hit + 180 {
                let s = [pos(g, 2), pos(g, 5)];
                let mid = [(s[0][0] + s[1][0]) * 0.5, (s[0][1] + s[1][1]) * 0.5];
                if f == hit + 90 {
                    prev_shin = s;
                    knee_hold_start = mid;
                } else {
                    for k in 0..2 {
                        knee_path += 0.5 * ((s[k][0] - prev_shin[k][0]).powi(2) + (s[k][1] - prev_shin[k][1]).powi(2)).sqrt();
                    }
                    prev_shin = s;
                }
                let sz = (s[0][2] + s[1][2]) * 0.5;
                knee_min_z = knee_min_z.min(sz);
                knee_max_z = knee_max_z.max(sz);
                pelv_hold_min_z = pelv_hold_min_z.min(pz);
                pelv_hold_max_z = pelv_hold_max_z.max(pz);
                if f == hit + 180 {
                    let drift = ((mid[0] - knee_hold_start[0]).powi(2) + (mid[1] - knee_hold_start[1]).powi(2)).sqrt();
                    println!("  kneel settled hold (1.5 s): shinZ {knee_min_z:.3}..{knee_max_z:.3} m, pelvisZ {pelv_hold_min_z:.3}..{pelv_hold_max_z:.3} m, knee slip path {knee_path:.3} m (net {drift:.3} m)");
                }
            }
            if crawl == 1 || crawl == 2 {
                let pp = pos(g, 0);
                let cz = pos(g, CHEST)[2];
                let hl = pos(g, 16)[2].min(pos(g, 20)[2]);
                if crawl_frames > 0 {
                    let spd = ((pp[0] - crawl_prev_p[0]).powi(2) + (pp[1] - crawl_prev_p[1]).powi(2)).sqrt() / DT;
                    if f >= crawl_at + 30 {
                        crawl_spd_min = crawl_spd_min.min(spd);
                        crawl_spd_max = crawl_spd_max.max(spd);
                    }
                }
                crawl_prev_p = pp;
                crawl_pz_sum += pp[2];
                crawl_cz_sum += cz;
                crawl_hz_min = crawl_hz_min.min(hl);
                crawl_frames += 1;
            }
            if down_at.is_none() && f > hit && hz < 0.6 {
                down_at = Some(f);
                println!("  {t:5.2} s DOWN, {}", lying(g).0);
            }
            if style == "crawl" && crawl == 0 && down_at.is_some_and(|d| f >= d + 20) {
                let (l, _) = lying(g);
                let pp = pos(g, 0);
                crawl_from = pp;
                crawl_at = f;
                // away from him (+y) as far as she can turn: along her own heading, swung 60 deg off him
                let target = [pp[0] + 2.6, pp[1] - 1.5, 0.0];
                send(g, w, "stopAllBehaviours", &[], &[], &[]);
                send(g, w, "learnedCrawl", &[("stiffness", 8.0), ("speed", 0.6)], &[("start", true)], &[("targetPosition", target)]);
                crawl = 1;
                println!("  {t:5.2} s crawl start ({l})");
            }
            if crawl == 1 && f == crawl_at + 60 * 3 {
                let pp = pos(g, 0);
                send(g, w, "learnedCrawl", &[("stiffness", 6.0), ("speed", 0.35)], &[("start", true)], &[("targetPosition", [pp[0] + 2.0, pp[1] - 1.0, 0.0])]);
                crawl = 2;
                println!("  {t:5.2} s crawl slower");
            }
            if crawl == 2 && f == crawl_at + 60 * 5 {
                send(g, w, "stopAllBehaviours", &[], &[], &[]);
                send(g, w, "bodyRelax", &[("relaxation", 90.0)], &[("start", true)], &[]);
                crawl = 3;
                let pp = pos(g, 0);
                let dist = ((pp[0] - crawl_from[0]).powi(2) + (pp[1] - crawl_from[1]).powi(2)).sqrt();
                let n = crawl_frames.max(1) as f32;
                println!("  {t:5.2} s crawl over: crawled {dist:.2} m, avg pelvisZ {:.3} m, avg chestZ {:.3} m, min handZ {crawl_hz_min:.3} m, spd {crawl_spd_min:.2}..{crawl_spd_max:.2} m/s",
                    crawl_pz_sum / n, crawl_cz_sum / n);
            }
            if f >= hit && (f - hit) % 30 == 0 && t <= 5.0 {
                let p = pos(g, 0);
                println!("  {t:5.2} s pelvis {pz:.2} head {hz:.2} at {:+.2} {:+.2}  {}", p[0] - p0[0], p[1] - p0[1], lying(g).0);
            }
        }
        let p1 = pos(g, 0);
        println!("  end: {}, moved {:.2} m, down at {}", lying(g).0, ((p1[0] - p0[0]).powi(2) + (p1[1] - p0[1]).powi(2)).sqrt(),
                 down_at.map_or("never".into(), |d| format!("{:.2} s", (d - hit) as f32 * DT)));
        nm_agent_destroy(g);
        nm_world_destroy(w);
    }
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    unsafe {
        assert!(delirium_physics::character::nm_init_character_file(c(&a[1]).as_ptr()) >= 0);
        let build = delirium_physics::character::nm_build_from_character(c(&std::fs::read_to_string(&a[2]).unwrap()).as_ptr());
        assert!(!build.is_null());
        let styles = ["fight", "lean15", "knees", "crawl", "flop"];
        if a.len() >= 4 {
            for s in a[3].split(',') {
                run(build, s);
            }
        } else {
            for s in styles {
                run(build, s);
            }
        }
    }
}
