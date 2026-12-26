mod gpu;
mod gs_hw;
mod input;
mod present;

use input::{background_test, WindowInput};
use present::GpuState;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use winit::application::ApplicationHandler;
use winit::dpi::PhysicalSize;
use winit::event::{DeviceEvent, DeviceId, WindowEvent};
use winit::event_loop::{ActiveEventLoop, ControlFlow, EventLoop};
use winit::window::{Window, WindowId};

#[repr(C)]
pub struct MohFpsInput {
    pub mouse_dx: f32,
    pub mouse_dy: f32,
    pub pad_buttons: u16,
    pub lx: f32,
    pub ly: f32,
    pub rx: f32,
    pub ry: f32,
}

type FrameCallback = extern "C" fn(*mut u32, *mut i32, *mut i32);

extern "C" {
    fn gs_hw_enable(on: i32);
}

static RUNNING: AtomicBool = AtomicBool::new(false);

struct MohApp {
    gpu: Option<GpuState>,
    _fb_cb: FrameCallback,
    input: WindowInput,
}

impl ApplicationHandler for MohApp {
    fn resumed(&mut self, event_loop: &ActiveEventLoop) {
        if self.gpu.is_none() {
            // setting window_size = <width>x<height>: size of the picture area at start
            let size = gpu::cfg("window_size", "1600x900");
            let (w, h) = size.split_once('x').and_then(|(w, h)| Some((w.trim().parse().ok()?, h.trim().parse().ok()?)))
                .filter(|&(w, h): &(u32, u32)| (320..=16384).contains(&w) && (180..=16384).contains(&h)).unwrap_or((1600, 900));
            let mut attrs = Window::default_attributes()
                .with_active(!background_test())
                .with_visible(!background_test())
                .with_inner_size(PhysicalSize::new(w, h));
            // In the middle of the screen: Windows' own choice put the lower part outside it.
            if let Some(m) = event_loop.primary_monitor().or_else(|| event_loop.available_monitors().next()) {
                let (at, all) = (m.position(), m.size());
                let edge = |all: u32, size: u32, frame: u32| (all.saturating_sub(size + frame) / 2) as i32;
                attrs = attrs.with_position(winit::dpi::PhysicalPosition::new(at.x + edge(all.width, w, 16), at.y + edge(all.height, h, 80)));
            }
            let win = Arc::new(event_loop.create_window(attrs).expect("create_window"));
            self.input.attach(&win);
            self.gpu = Some(GpuState::new(win, self._fb_cb));
        }
    }

    fn device_event(&mut self, _el: &ActiveEventLoop, _id: DeviceId, event: DeviceEvent) {
        self.input.device_event(&event);
    }

    fn window_event(&mut self, event_loop: &ActiveEventLoop, _id: WindowId, event: WindowEvent) {
        if let Some(gpu) = &self.gpu { self.input.window_event(&gpu.window, &event); }
        match event {
            WindowEvent::CloseRequested => {
                RUNNING.store(false, Ordering::SeqCst);
                event_loop.exit();
            }
            WindowEvent::Resized(sz) => {
                    if let Some(gpu) = &mut self.gpu {
                    gpu.resize(sz.width, sz.height);
                }
            }
            WindowEvent::RedrawRequested => {
                // Cap the presenter at the refresh rate of the screen: some drivers ignore FIFO when the swapchain is
                // not composited, and an uncapped loop steals a core from the game thread.
                {
                    static LAST: std::sync::Mutex<Option<std::time::Instant>> = std::sync::Mutex::new(None);
                    static HZ: std::sync::Mutex<(u32, u32)> = std::sync::Mutex::new((0, 60_000)); // frame count, refresh rate in mHz
                    let mut hz = HZ.lock().unwrap();
                    if hz.0 % 256 == 0 {
                        hz.1 = self.gpu.as_ref().and_then(|g| g.window.current_monitor()).and_then(|m| m.refresh_rate_millihertz()).unwrap_or(60_000).clamp(30_000, 360_000);
                    }
                    hz.0 = hz.0.wrapping_add(1);
                    let hz = hz.1;
                    // a little shorter than one refresh: vsync does the exact timing
                    let frame = std::time::Duration::from_micros(980_000_000 / hz as u64);
                    let mut last = LAST.lock().unwrap();
                    if let Some(t) = *last {
                        let el = t.elapsed();
                        if el < frame { std::thread::sleep(frame - el); }
                    }
                    *last = Some(std::time::Instant::now());
                }
                if let Some(gpu) = &mut self.gpu {
                    self.input.update_capture(&gpu.window);
                    gpu.render();
                    gpu.window.request_redraw();
                }
            }
            _ => {}
        }
    }
}

#[no_mangle]
pub extern "C" fn moh_render_run_window(fb_cb: FrameCallback, _input: *mut MohFpsInput) {
    std::panic::set_hook(Box::new(|info| {
        let msg = format!("\n=== [RUST PANIC] ===\n{}\n", info);
        eprintln!("{}", msg);
        if let Ok(mut p) = std::env::current_exe() {
            p.set_file_name("crash.log");
            if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(p) {
                use std::io::Write;
                let _ = f.write_all(msg.as_bytes());
            }
        }
    }));
    // renderer = hw (default) | sw: the GS thread switches at the first displayed frame after the
    // GPU device exists; without dual source blending the software renderer stays on.
    unsafe { gs_hw_enable((gpu::cfg("renderer", "hw") != "sw") as i32); }
    RUNNING.store(true, Ordering::SeqCst);
    let event_loop = EventLoop::new().expect("winit EventLoop");
    event_loop.set_control_flow(ControlFlow::Poll);
    input::listen(&event_loop);
    let mut app = MohApp {
        gpu: None,
        _fb_cb: fb_cb,
        input: WindowInput::new(),
    };
    let _ = event_loop.run_app(&mut app);
    RUNNING.store(false, Ordering::SeqCst);
}

#[no_mangle]
pub extern "C" fn moh_render_is_running() -> i32 {
    if RUNNING.load(Ordering::SeqCst) { 1 } else { 0 }
}
