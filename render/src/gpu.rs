//! The GPU device shared by the GS renderer (gs_hw.rs) and the window presenter (present.rs).
use std::ffi::{c_char, CStr, CString};
use std::sync::{Arc, OnceLock};
use winit::window::Window;

pub struct Gpu {
    pub instance: wgpu::Instance,
    pub adapter: wgpu::Adapter,
    pub device: wgpu::Device,
    pub queue: wgpu::Queue,
    /// The features the GS renderer cannot work without.
    pub gs_capable: bool,
    pub timestamps: bool,
}

static GPU: OnceLock<Arc<Gpu>> = OnceLock::new();

pub fn get() -> Option<Arc<Gpu>> {
    GPU.get().cloned()
}

extern "C" {
    fn moh_cfg_str(name: *const c_char, def: *const c_char) -> *const c_char;
}

/// Player setting: MOH_<NAME>, then moh.ini (runtime/moh_config.h).
pub fn cfg(name: &str, def: &str) -> String {
    let n = CString::new(name).unwrap();
    let d = CString::new(def).unwrap();
    unsafe {
        let p = moh_cfg_str(n.as_ptr(), d.as_ptr());
        if p.is_null() { def.to_string() } else { CStr::from_ptr(p).to_string_lossy().trim().to_lowercase() }
    }
}

pub fn cfg_int(name: &str, def: i32) -> i32 {
    cfg(name, &def.to_string()).parse().unwrap_or(def)
}

fn log_error(msg: &str) {
    eprintln!("{}", msg);
    if let Ok(mut p) = std::env::current_exe() {
        p.set_file_name("crash.log");
        if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(p) {
            use std::io::Write;
            let _ = f.write_all(msg.as_bytes());
        }
    }
}

pub fn create(window: Option<Arc<Window>>) -> Option<(Arc<Gpu>, Option<wgpu::Surface<'static>>)> {
    // backend = auto|vulkan|dx12
    let backends = match cfg("backend", "auto").as_str() {
        "vulkan" => wgpu::Backends::VULKAN,
        "dx12" => wgpu::Backends::DX12,
        _ => wgpu::Backends::PRIMARY,
    };
    let instance = wgpu::Instance::new(&wgpu::InstanceDescriptor { backends, ..Default::default() });
    let surface = match window {
        Some(w) => Some(instance.create_surface(w).ok()?),
        None => None,
    };
    let adapter = pollster::block_on(instance.request_adapter(&wgpu::RequestAdapterOptions {
        power_preference: wgpu::PowerPreference::HighPerformance,
        compatible_surface: surface.as_ref(),
        force_fallback_adapter: false,
    }))?;
    let info = adapter.get_info();
    let have = adapter.features();
    let dual = have.contains(wgpu::Features::DUAL_SOURCE_BLENDING);
    let ts = have.contains(wgpu::Features::TIMESTAMP_QUERY);
    let mut features = wgpu::Features::empty();
    if dual { features |= wgpu::Features::DUAL_SOURCE_BLENDING; }
    if ts { features |= wgpu::Features::TIMESTAMP_QUERY; }
    let (device, queue) = pollster::block_on(adapter.request_device(
        &wgpu::DeviceDescriptor {
            label: Some("moh"),
            required_features: features,
            required_limits: adapter.limits(),
            memory_hints: Default::default(),
        },
        None,
    ))
    .ok()?;
    println!("[RENDER] {} ({:?}), dual source blending {}", info.name, info.backend, if dual { "yes" } else { "no" });
    device.on_uncaptured_error(Box::new(|err| {
        use std::sync::atomic::{AtomicU32, Ordering};
        static N: AtomicU32 = AtomicU32::new(0);
        if N.fetch_add(1, Ordering::Relaxed) < 8 {
            log_error(&format!("\n=== [WGPU ERROR] ===\n{}\n", err));
        }
    }));
    let gpu = Arc::new(Gpu { instance, adapter, device, queue, gs_capable: dual, timestamps: ts });
    let _ = GPU.set(gpu.clone());
    Some((gpu, surface))
}
