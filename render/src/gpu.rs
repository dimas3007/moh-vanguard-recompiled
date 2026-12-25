//! The GPU device shared by the GS renderer (gs_hw.rs) and the window presenter (present.rs).
use std::ffi::{c_char, CStr, CString};
use std::sync::{Arc, OnceLock};
use winit::window::Window;

pub struct Gpu {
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

/// `Err` explains why there is no usable GPU; the caller then stays with the software renderer.
pub fn create(window: Option<Arc<Window>>) -> Result<(Arc<Gpu>, Option<wgpu::Surface<'static>>), String> {
    // backend = auto|vulkan|dx12|gdi (gdi: no GPU at all, see present.rs)
    let backends = match cfg("backend", "auto").as_str() {
        "vulkan" => wgpu::Backends::VULKAN,
        "dx12" => wgpu::Backends::DX12,
        "gdi" => return Err("backend = gdi".into()),
        _ => wgpu::Backends::PRIMARY,
    };
    let instance = wgpu::Instance::new(&wgpu::InstanceDescriptor { backends, ..Default::default() });
    let surface = match window {
        Some(w) => Some(instance.create_surface(w).map_err(|e| format!("no drawing surface for the window: {e}"))?),
        None => None,
    };
    let adapter = pollster::block_on(instance.request_adapter(&wgpu::RequestAdapterOptions {
        power_preference: wgpu::PowerPreference::HighPerformance,
        compatible_surface: surface.as_ref(),
        force_fallback_adapter: false,
    })).ok_or("no Vulkan or Direct3D 12 device found")?;
    let info = adapter.get_info();
    let have = adapter.features();
    let cpu = info.device_type == wgpu::DeviceType::Cpu;
    let dual = have.contains(wgpu::Features::DUAL_SOURCE_BLENDING);
    let ts = have.contains(wgpu::Features::TIMESTAMP_QUERY);
    let mut features = wgpu::Features::empty();
    if dual { features |= wgpu::Features::DUAL_SOURCE_BLENDING; }
    // 2x and 8x MSAA
    features |= have & wgpu::Features::TEXTURE_ADAPTER_SPECIFIC_FORMAT_FEATURES;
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
    .map_err(|e| format!("{} ({:?}) does not start: {e}", info.name, info.backend))?;
    println!("[RENDER] {} ({:?}), dual source blending {}", info.name, info.backend, if dual { "yes" } else { "no" });
    if cpu || !dual {
        println!("[RENDER] {}: the software GS renderer stays on", if cpu { "this device is a CPU emulation" } else { "dual source blending is missing" });
    }
    device.on_uncaptured_error(Box::new(|err| {
        use std::sync::atomic::{AtomicU32, Ordering};
        static N: AtomicU32 = AtomicU32::new(0);
        if N.fetch_add(1, Ordering::Relaxed) < 8 {
            log_error(&format!("\n=== [WGPU ERROR] ===\n{}\n", err));
        }
    }));
    let gpu = Arc::new(Gpu { adapter, device, queue, gs_capable: dual && !cpu, timestamps: ts });
    let _ = GPU.set(gpu.clone());
    Ok((gpu, surface))
}
