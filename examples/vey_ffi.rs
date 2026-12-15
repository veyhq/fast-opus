//! vey_ffi.rs — мінімальний Rust FFI-приклад споживання libfastopus
//! (extern "C") для хоста vey. Копіювати в vey як модуль
//! `src/audio/fastopus_ffi.rs` і збирати через build.rs, що компілює
//! fast-opus статично в third_party (див. нижче).
//!
//! Схема складання в vey:
//!   build.rs: cmake -S vendor/fast-opus -B target/... && cargo:rustc-link-...
//!   Або простіше (dev): vendor/fast-opus скопійовано, лінк на готовий .lib.
//!
//! Цей файл — робочий приклад, а НЕ частина крейту vey: він компілюється
//! як окремий бінері проти libfastopus для перевірки ABI сумісності.

#![allow(non_camel_case_types, dead_code)]

use std::ffi::{c_char, c_int, c_uint, c_void, CStr, CString};
use std::ptr;

// Дзеркала публічних типів include/fast_opus.h (C11 ABI, layout сумісний).
#[repr(C)]
#[derive(Clone, Copy)]
pub struct fo_allocator {
    pub alloc: Option<extern "C" fn(usize, *mut c_void) -> *mut c_void>,
    pub free: Option<extern "C" fn(*mut c_void, *mut c_void)>,
    pub user: *mut c_void,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct fo_config {
    pub allocator: fo_allocator,
    pub channels: u32,        // 0 = 2
    pub format: i32,          // fo_pcm_format: S16=0, FLOAT=1
    pub quality: i32,         // 0=FAST, 1=HQ
    pub ring_frames: u32,     // 0 = 48000
    pub target_sample_rate: u32, // 0 = 48000
    pub flags: u32,
}

#[repr(C)]
#[derive(Default, Clone, Copy)]
pub struct fo_stats {
    pub packets_decoded: u64,
    pub packets_dropped: u64,
    pub plc_frames: u64,
    pub underrun_events: u64,
    pub frames_output: u64,
    pub samples_dropped: u64,
}

pub type fo_status = i32;
pub const FO_OK: fo_status = 0;
pub const FO_PCM_S16: i32 = 0;
pub const FO_PCM_FLOAT: i32 = 1;
pub const FO_RESAMPLE_HQ: i32 = 1;

extern "C" {
    fn fo_create(handle_out: *mut *mut c_void, cfg: *const fo_config) -> fo_status;
    fn fo_destroy(h: *mut c_void);
    fn fo_open_file(h: *mut c_void, path: *const c_char) -> fo_status;
    fn fo_read_pcm(h: *mut c_void, data: *mut c_void, max_frames: usize) -> i64;
    fn fo_get_duration_seconds(h: *mut c_void) -> f64;
    fn fo_get_stats(h: *mut c_void, out: *mut fo_stats) -> fo_status;
    fn fo_platform() -> i32;
    fn fo_platform_name() -> *const c_char;
    fn fo_version() -> u32;
}

pub struct Engine(*mut c_void);

impl Engine {
    pub fn new_stereo_s16() -> Option<Engine> {
        let cfg = fo_config {
            allocator: fo_allocator { alloc: None, free: None, user: ptr::null_mut() },
            channels: 2,
            format: FO_PCM_S16,
            quality: FO_RESAMPLE_HQ,
            ring_frames: 0,
            target_sample_rate: 48000,
            flags: 0,
        };
        let mut h: *mut c_void = ptr::null_mut();
        let st = unsafe { fo_create(&mut h, &cfg) };
        if st != FO_OK || h.is_null() { None } else { Some(Engine(h)) }
    }

    pub fn open_file(&self, path: &str) -> Result<(), fo_status> {
        let c = CString::new(path).map_err(|_| -1)?;
        let st = unsafe { fo_open_file(self.0, c.as_ptr()) };
        if st == FO_OK { Ok(()) } else { Err(st) }
    }

    pub fn duration_seconds(&self) -> f64 {
        unsafe { fo_get_duration_seconds(self.0) }
    }

    pub fn read_pcm(&self, out: &mut [i16]) -> i64 {
        unsafe { fo_read_pcm(self.0, out.as_mut_ptr() as *mut c_void, out.len() / 2) }
    }

    pub fn stats(&self) -> fo_stats {
        let mut s = fo_stats::default();
        unsafe { fo_get_stats(self.0, &mut s) };
        s
    }
}

impl Drop for Engine {
    fn drop(&mut self) {
        unsafe { fo_destroy(self.0) };
    }
}

fn main() {
    let ver = unsafe { fo_version() };
    let plat = unsafe { fo_platform() };
    let pname = unsafe {
        let p = fo_platform_name();
        if p.is_null() { String::from("<null>") }
            else { CStr::from_ptr(p).to_string_lossy().into_owned() }
    };
    eprintln!("fastopus ver={}.{}.{} platform={} ({})",
              ver >> 16, (ver >> 8) & 0xff, ver & 0xff, plat, pname);

    let args: Vec<String> = std::env::args().collect();
    let path = if args.len() > 1 { args[1].as_str() } else { "fixture.opus" };
    let eng = Engine::new_stereo_s16().expect("fo_create failed");
    eng.open_file(path).expect("open failed");
    eprintln!("duration: {:.3} s", eng.duration_seconds());

    let mut buf = vec![0i16; 5760 * 2];
    let mut total: i64 = 0;
    loop {
        let n = eng.read_pcm(&mut buf);
        if n <= 0 { break; }
        total += n;
    }
    let s = eng.stats();
    eprintln!("decoded frames={} packets={} dropped={}",
              total, s.packets_decoded, s.packets_dropped);
    assert!(total > 0, "no PCM decoded");
}
