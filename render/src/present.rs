//! Shows the finished GS frame in the window, always stretched to the picture shape in setting
//! aspect: the game itself draws 3D, menus and movies for that shape. Also window screenshots for
//! tests, and a plain GDI output for hosts where wgpu does not start.
use crate::gpu::{self, Gpu};
use crate::gs_hw;
use crate::FrameCallback;
use std::sync::atomic::Ordering::Relaxed;
use std::sync::{Arc, Mutex};
use winit::window::Window;

const SOFT_W: u32 = 640;
const SOFT_H: u32 = 448;

extern "C" {
    fn gs_hw_active() -> i32;
}

const SHADER: &str = r#"
struct P { taps: vec2<f32>, size: vec2<f32>, arrow: vec4<f32> };
@group(0) @binding(0) var tex: texture_2d<f32>;
@group(0) @binding(1) var smp: sampler;
@group(0) @binding(2) var<uniform> p: P;
struct V { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
@vertex fn vs(@builtin(vertex_index) i: u32) -> V {
    var o: V;
    let c = vec2<f32>(f32((i << 1u) & 2u), f32(i & 2u));
    o.uv = c;
    o.pos = vec4<f32>(c.x * 2.0 - 1.0, 1.0 - c.y * 2.0, 0.0, 1.0);
    return o;
}
// Average over the area of one output pixel: exact at 1:1, no shimmer when scaling down.
@fragment fn fs(v: V) -> @location(0) vec4<f32> {
    var s = vec3<f32>(0.0);
    for (var y = 0.0; y < p.taps.y; y += 1.0) {
        for (var x = 0.0; x < p.taps.x; x += 1.0) {
            let d = ((vec2<f32>(x, y) + 0.5) / p.taps - 0.5) / p.size;
            s += textureSampleLevel(tex, smp, v.uv + d, 0.0).rgb;
        }
    }
    return vec4<f32>(arrow(s / (p.taps.x * p.taps.y), v.pos.xy), 1.0);
}
// The menu pointer: arrow.xy = tip, arrow.z = output pixels per unit, 0 = not shown.
fn arrow(under: vec3<f32>, pos: vec2<f32>) -> vec3<f32> {
    if (p.arrow.z <= 0.0) { return under; }
    let q = (pos - p.arrow.xy) / p.arrow.z;
    if (q.x < -3.0 || q.y < -3.0 || q.x > 17.0 || q.y > 24.0) { return under; }
    var pt = array<vec2<f32>, 7>(vec2<f32>(0.0, 0.0), vec2<f32>(0.0, 17.0), vec2<f32>(4.0, 13.3), vec2<f32>(6.7, 19.5),
                                 vec2<f32>(9.4, 18.3), vec2<f32>(6.8, 12.3), vec2<f32>(12.2, 12.2));
    var d = 1e9;
    var inside = false;
    var j = 6;
    for (var i = 0; i < 7; i++) {
        let a = pt[i];
        let e = pt[j] - a;
        let w = q - a;
        let c = w - e * clamp(dot(w, e) / dot(e, e), 0.0, 1.0);
        d = min(d, dot(c, c));
        if ((a.y > q.y) != (pt[j].y > q.y) && q.x < e.x * (q.y - a.y) / e.y + a.x) { inside = !inside; }
        j = i;
    }
    let s = select(sqrt(d), -sqrt(d), inside);
    let aa = 0.5 / p.arrow.z;
    let edge = mix(under, vec3<f32>(0.05), 1.0 - smoothstep(1.2 - aa, 1.2 + aa, s));
    return mix(edge, vec3<f32>(0.96), 1.0 - smoothstep(-aa, aa, s));
}
"#;

#[repr(C)]
#[derive(Copy, Clone)]
struct P { taps: [f32; 2], size: [f32; 2], arrow: [f32; 4] }

/// Largest rectangle of the given shape centred in w x h.
fn fit(w: u32, h: u32, aspect: f32) -> [f32; 4] {
    let (fw, fh) = (w as f32, h as f32);
    let (mut pw, mut ph) = (fw, (fw / aspect).round());
    if ph > fh { ph = fh; pw = (fh * aspect).round(); }
    if (pw - fw).abs() < 2.0 { pw = fw; }
    if (ph - fh).abs() < 2.0 { ph = fh; }
    [((fw - pw) * 0.5).floor(), ((fh - ph) * 0.5).floor(), pw, ph]
}

/// Rectangle of the picture in a window of w x h.
pub fn picture(w: u32, h: u32) -> [f32; 4] { fit(w, h, parse_aspect()) }

/// Where hle/menu_mouse.c wants the menu pointer in picture r: tip in pixels, pixels per unit (0 = hidden), 0.
fn arrow(r: [f32; 4]) -> [f32; 4] {
    extern "C" { fn moh_pointer(fx: *mut f32, fy: *mut f32) -> i32; }
    let (mut x, mut y) = (0f32, 0f32);
    if unsafe { moh_pointer(&mut x, &mut y) } == 0 { return [0.0; 4]; }
    [r[0] + x * r[2], r[1] + y * r[3], (r[3] / 800.0).max(0.6), 0.0]
}

/// Setting aspect: "16:9" or "1.778", limited to 4:3 .. 2.4.
fn parse_aspect() -> f32 {
    // hle/widescreen.c reads the setting, for the game and for the window
    extern "C" { fn moh_aspect() -> f32; }
    unsafe { moh_aspect() }
}

/// Draws one frame into any target view.
pub struct Composer {
    gpu: Arc<Gpu>,
    bgl: wgpu::BindGroupLayout,
    layout: wgpu::PipelineLayout,
    module: wgpu::ShaderModule,
    pipes: Vec<(wgpu::TextureFormat, wgpu::RenderPipeline)>,
    smp: wgpu::Sampler,
    aspect: f32,
}

impl Composer {
    pub fn new(gpu: Arc<Gpu>) -> Self {
        let d = &gpu.device;
        let vis = wgpu::ShaderStages::FRAGMENT;
        let bgl = d.create_bind_group_layout(&wgpu::BindGroupLayoutDescriptor { label: None, entries: &[
            wgpu::BindGroupLayoutEntry { binding: 0, visibility: vis, count: None, ty: wgpu::BindingType::Texture { sample_type: wgpu::TextureSampleType::Float { filterable: true }, view_dimension: wgpu::TextureViewDimension::D2, multisampled: false } },
            wgpu::BindGroupLayoutEntry { binding: 1, visibility: vis, count: None, ty: wgpu::BindingType::Sampler(wgpu::SamplerBindingType::Filtering) },
            wgpu::BindGroupLayoutEntry { binding: 2, visibility: vis, count: None, ty: wgpu::BindingType::Buffer { ty: wgpu::BufferBindingType::Uniform, has_dynamic_offset: false, min_binding_size: None } },
        ] });
        let layout = d.create_pipeline_layout(&wgpu::PipelineLayoutDescriptor { label: None, bind_group_layouts: &[&bgl], push_constant_ranges: &[] });
        let module = d.create_shader_module(wgpu::ShaderModuleDescriptor { label: Some("present"), source: wgpu::ShaderSource::Wgsl(SHADER.into()) });
        let smp = d.create_sampler(&wgpu::SamplerDescriptor { mag_filter: wgpu::FilterMode::Linear, min_filter: wgpu::FilterMode::Linear, ..Default::default() });
        Composer { bgl, layout, module, pipes: Vec::new(), smp, aspect: parse_aspect(), gpu }
    }

    /// Rectangle of the picture in a window.
    pub fn rect(&self, w: u32, h: u32) -> [f32; 4] { fit(w, h, self.aspect) }

    fn pipe(&mut self, format: wgpu::TextureFormat) -> wgpu::RenderPipeline {
        if let Some((_, p)) = self.pipes.iter().find(|(f, _)| *f == format) { return p.clone(); }
        let p = self.gpu.device.create_render_pipeline(&wgpu::RenderPipelineDescriptor {
            label: None, layout: Some(&self.layout),
            vertex: wgpu::VertexState { module: &self.module, entry_point: Some("vs"), buffers: &[], compilation_options: Default::default() },
            fragment: Some(wgpu::FragmentState { module: &self.module, entry_point: Some("fs"), compilation_options: Default::default(),
                targets: &[Some(wgpu::ColorTargetState { format, blend: None, write_mask: wgpu::ColorWrites::ALL })] }),
            primitive: Default::default(), depth_stencil: None, multisample: Default::default(), multiview: None, cache: None,
        });
        self.pipes.push((format, p.clone()));
        p
    }

    fn bind(&self, src: &wgpu::TextureView, taps: [f32; 2], size: [f32; 2], arrow: [f32; 4]) -> wgpu::BindGroup {
        let d = &self.gpu.device;
        let b = d.create_buffer(&wgpu::BufferDescriptor { label: None, size: 32, usage: wgpu::BufferUsages::UNIFORM | wgpu::BufferUsages::COPY_DST, mapped_at_creation: false });
        let p = P { taps, size, arrow };
        self.gpu.queue.write_buffer(&b, 0, unsafe { std::slice::from_raw_parts(&p as *const P as *const u8, 32) });
        d.create_bind_group(&wgpu::BindGroupDescriptor { label: None, layout: &self.bgl, entries: &[
            wgpu::BindGroupEntry { binding: 0, resource: wgpu::BindingResource::TextureView(src) },
            wgpu::BindGroupEntry { binding: 1, resource: wgpu::BindingResource::Sampler(&self.smp) },
            wgpu::BindGroupEntry { binding: 2, resource: b.as_entire_binding() }] })
    }

    pub fn draw(&mut self, enc: &mut wgpu::CommandEncoder, dst: &wgpu::TextureView, format: wgpu::TextureFormat, w: u32, h: u32,
                src: &wgpu::TextureView, sw: u32, sh: u32) {
        let r = self.rect(w, h);
        let taps = |s: u32, d: f32| (s as f32 / d - 0.05).ceil().clamp(1.0, 8.0);
        let b = self.bind(src, [taps(sw, r[2]), taps(sh, r[3])], [r[2], r[3]], arrow(r));
        let p = self.pipe(format);
        let mut rp = enc.begin_render_pass(&wgpu::RenderPassDescriptor {
            label: None,
            color_attachments: &[Some(wgpu::RenderPassColorAttachment { view: dst, resolve_target: None,
                ops: wgpu::Operations { load: wgpu::LoadOp::Clear(wgpu::Color::BLACK), store: wgpu::StoreOp::Store } })],
            depth_stencil_attachment: None, timestamp_writes: None, occlusion_query_set: None,
        });
        rp.set_pipeline(&p);
        rp.set_viewport(r[0], r[1], r[2], r[3], 0.0, 1.0);
        rp.set_bind_group(0, &b, &[]);
        rp.draw(0..3, 0..1);
    }
}

/// Window screenshot requested by moh_render_shot (headless: composed by the caller's thread).
static SHOT: Mutex<Option<String>> = Mutex::new(None);

fn save_ppm(path: &str, w: u32, h: u32, px: &[u8], bpr: usize) {
    let mut out = format!("P6\n{} {}\n255\n", w, h).into_bytes();
    for y in 0..h as usize { for x in 0..w as usize { out.extend_from_slice(&px[y * bpr + x * 4..][..3]); } }
    let _ = std::fs::write(path, out);
}

/// Compose a frame at w x h as the window shows it and write it as PPM.
fn shot(c: &mut Composer, path: &str, w: u32, h: u32, src: &wgpu::TextureView, sw: u32, sh: u32) {
    let g = c.gpu.clone();
    let d = &g.device;
    let t = d.create_texture(&wgpu::TextureDescriptor {
        label: None, size: wgpu::Extent3d { width: w, height: h, depth_or_array_layers: 1 }, mip_level_count: 1, sample_count: 1,
        dimension: wgpu::TextureDimension::D2, format: wgpu::TextureFormat::Rgba8Unorm,
        usage: wgpu::TextureUsages::RENDER_ATTACHMENT | wgpu::TextureUsages::COPY_SRC, view_formats: &[],
    });
    let mut enc = d.create_command_encoder(&Default::default());
    c.draw(&mut enc, &t.create_view(&Default::default()), wgpu::TextureFormat::Rgba8Unorm, w, h, src, sw, sh);
    let bpr = (w * 4 + 255) & !255;
    let b = d.create_buffer(&wgpu::BufferDescriptor { label: None, size: (bpr * h) as u64, usage: wgpu::BufferUsages::COPY_DST | wgpu::BufferUsages::MAP_READ, mapped_at_creation: false });
    enc.copy_texture_to_buffer(
        t.as_image_copy(),
        wgpu::TexelCopyBufferInfo { buffer: &b, layout: wgpu::TexelCopyBufferLayout { offset: 0, bytes_per_row: Some(bpr), rows_per_image: None } },
        wgpu::Extent3d { width: w, height: h, depth_or_array_layers: 1 });
    g.queue.submit(std::iter::once(enc.finish()));
    b.slice(..).map_async(wgpu::MapMode::Read, |_| {});
    d.poll(wgpu::Maintain::Wait);
    save_ppm(path, w, h, &b.slice(..).get_mapped_range(), bpr as usize);
}

/// Screenshot of the presented picture. With a window it is taken from the next presented frame at
/// window size (w, h ignored), without one it is composed at w x h now. 1 if taken or queued.
#[no_mangle]
pub extern "C" fn moh_render_shot(path: *const std::ffi::c_char, w: u32, h: u32) -> i32 {
    let path = unsafe { std::ffi::CStr::from_ptr(path) }.to_string_lossy().into_owned();
    if crate::moh_render_is_running() != 0 { *SHOT.lock().unwrap() = Some(path); return 1; }
    let (Some(g), Some(s)) = (gpu::get(), gs_hw::SHOWN.lock().unwrap().clone()) else { return 0 };
    let mut c = Composer::new(g);
    shot(&mut c, &path, w.clamp(16, 8192), h.clamp(16, 8192), &s.view, s.tex.width(), s.tex.height());
    1
}

/// Everything the wgpu output needs.
struct Wg {
    gpu: Arc<Gpu>,
    surface: wgpu::Surface<'static>,
    config: wgpu::SurfaceConfiguration,
    comp: Composer,
    soft: wgpu::Texture,
    soft_view: wgpu::TextureView,
}

pub struct GpuState {
    pub window: Arc<Window>,
    wg: Option<Wg>, // None: GDI
    size: (u32, u32),
    buf: Vec<u32>,
    fb_cb: FrameCallback,
    shot_dir: Option<(String, f32, std::time::Instant, u32)>,
}

impl Wg {
    fn new(window: Arc<Window>) -> Result<Self, String> {
        let size = window.inner_size();
        let (gpu, surface) = gpu::create(Some(window))?;
        let surface = surface.ok_or("no drawing surface")?;
        let caps = surface.get_capabilities(&gpu.adapter);
        // Plain UNORM: GS colours are already display values.
        let format = caps.formats.iter().copied().find(|f| !f.is_srgb()).or(caps.formats.first().copied()).ok_or("the GPU cannot draw into this window")?;
        let vsync = gpu::cfg_int("vsync", 1) != 0;
        let config = wgpu::SurfaceConfiguration {
            usage: wgpu::TextureUsages::RENDER_ATTACHMENT, format, width: size.width.max(1), height: size.height.max(1),
            present_mode: if vsync { wgpu::PresentMode::AutoVsync } else { wgpu::PresentMode::AutoNoVsync },
            alpha_mode: caps.alpha_modes[0], view_formats: vec![], desired_maximum_frame_latency: 1,
        };
        surface.configure(&gpu.device, &config);
        let soft = gpu.device.create_texture(&wgpu::TextureDescriptor {
            label: None, size: wgpu::Extent3d { width: SOFT_W, height: SOFT_H, depth_or_array_layers: 1 }, mip_level_count: 1, sample_count: 1,
            dimension: wgpu::TextureDimension::D2, format: wgpu::TextureFormat::Rgba8Unorm,
            usage: wgpu::TextureUsages::TEXTURE_BINDING | wgpu::TextureUsages::COPY_DST, view_formats: &[],
        });
        let soft_view = soft.create_view(&Default::default());
        let s = Wg { comp: Composer::new(gpu.clone()), gpu, surface, config, soft, soft_view };
        s.publish_size();
        Ok(s)
    }

    /// Tell the GS renderer how large the picture is (scale = window).
    fn publish_size(&self) {
        let r = self.comp.rect(self.config.width, self.config.height);
        gs_hw::WANT_W.store(r[2] as u32, Relaxed);
        gs_hw::WANT_H.store(r[3] as u32, Relaxed);
    }
}

impl GpuState {
    pub fn new(window: Arc<Window>, fb_cb: FrameCallback) -> Self {
        let size = window.inner_size();
        let wg = Wg::new(window.clone()).map_err(|e| {
            println!("[RENDER] {e}: using the software renderer (640x448) with GDI output. Update the graphics driver for full quality.");
        }).ok();
        // MOH_WINDOW_SHOTS=<dir>[,<seconds>]: save what the window shows every few seconds (tests).
        let shot_dir = std::env::var("MOH_WINDOW_SHOTS").ok().filter(|s| !s.is_empty()).map(|s| {
            let (d, t) = s.rsplit_once(',').map(|(d, t)| (d.to_string(), t.parse().unwrap_or(5.0))).unwrap_or((s.clone(), 5.0));
            (d, t, std::time::Instant::now(), 0)
        });
        GpuState { window, wg, size: (size.width, size.height), buf: vec![0; (SOFT_W * SOFT_H) as usize], fb_cb, shot_dir }
    }

    pub fn resize(&mut self, w: u32, h: u32) {
        if w == 0 || h == 0 { return; }
        self.size = (w, h);
        if let Some(g) = &mut self.wg {
            g.config.width = w;
            g.config.height = h;
            g.surface.configure(&g.gpu.device, &g.config);
            g.publish_size();
        }
    }

    pub fn render(&mut self) {
        let hw = if unsafe { gs_hw_active() } != 0 { gs_hw::SHOWN.lock().unwrap().clone() } else { None };
        if hw.is_none() {
            let (mut w, mut h) = (0i32, 0i32);
            (self.fb_cb)(self.buf.as_mut_ptr(), &mut w, &mut h);
        }
        let mut path = SHOT.lock().unwrap().take();
        if let Some((dir, every, last, n)) = &mut self.shot_dir {
            if last.elapsed().as_secs_f32() >= *every { *last = std::time::Instant::now(); path = Some(format!("{}/w{:04}.ppm", dir, n)); *n += 1; }
        }
        let bytes = unsafe { std::slice::from_raw_parts(self.buf.as_ptr() as *const u8, self.buf.len() * 4) };
        let Some(g) = &mut self.wg else {
            let a = arrow([0.0, 0.0, SOFT_W as f32, SOFT_H as f32]);
            for y in 0..14usize { for x in 0..=y * 2 / 3 { // a plain triangle is enough here
                let (px, py) = (a[0] as usize + x, a[1] as usize + y);
                if a[2] > 0.0 && px < SOFT_W as usize && py < SOFT_H as usize {
                    self.buf[py * SOFT_W as usize + px] = if x == 0 || x == y * 2 / 3 || y == 13 { 0xFF00_0000 } else { 0xFFFF_FFFF };
                }
            } }
            let bytes = unsafe { std::slice::from_raw_parts(self.buf.as_ptr() as *const u8, self.buf.len() * 4) };
            gdi::show(&self.window, &self.buf, SOFT_W, SOFT_H, fit(self.size.0, self.size.1, parse_aspect()), self.size);
            if let Some(p) = path { save_ppm(&p, SOFT_W, SOFT_H, bytes, SOFT_W as usize * 4); }
            return;
        };
        let (view, sw, sh) = match &hw {
            Some(s) => (s.view.clone(), s.tex.width(), s.tex.height()),
            None => {
                g.gpu.queue.write_texture(g.soft.as_image_copy(), bytes,
                    wgpu::TexelCopyBufferLayout { offset: 0, bytes_per_row: Some(SOFT_W * 4), rows_per_image: None },
                    wgpu::Extent3d { width: SOFT_W, height: SOFT_H, depth_or_array_layers: 1 });
                (g.soft_view.clone(), SOFT_W, SOFT_H)
            }
        };
        let (w, h) = (g.config.width, g.config.height);
        if let Some(p) = path { shot(&mut g.comp, &p, w, h, &view, sw, sh); }
        let frame = match g.surface.get_current_texture() {
            Ok(f) => f,
            Err(_) => { g.surface.configure(&g.gpu.device, &g.config); return; }
        };
        let mut enc = g.gpu.device.create_command_encoder(&Default::default());
        g.comp.draw(&mut enc, &frame.texture.create_view(&Default::default()), g.config.format, w, h, &view, sw, sh);
        g.gpu.queue.submit(std::iter::once(enc.finish()));
        frame.present();
    }
}

/// Output without a GPU: the 640x448 software frame, stretched by GDI.
mod gdi {
    use std::ffi::c_void;
    use winit::raw_window_handle::{HasWindowHandle, RawWindowHandle};

    #[repr(C)]
    struct Info { size: u32, w: i32, h: i32, planes: u16, bits: u16, comp: u32, bytes: u32, xppm: i32, yppm: i32, used: u32, important: u32, masks: [u32; 3] }

    #[link(name = "user32")]
    extern "system" {
        fn GetDC(w: isize) -> *mut c_void;
        fn ReleaseDC(w: isize, dc: *mut c_void) -> i32;
    }
    #[link(name = "gdi32")]
    extern "system" {
        fn SetStretchBltMode(dc: *mut c_void, mode: i32) -> i32;
        fn PatBlt(dc: *mut c_void, x: i32, y: i32, w: i32, h: i32, rop: u32) -> i32;
        fn StretchDIBits(dc: *mut c_void, x: i32, y: i32, w: i32, h: i32, sx: i32, sy: i32, sw: i32, sh: i32, bits: *const c_void, info: *const Info, usage: u32, rop: u32) -> i32;
    }

    pub fn show(win: &winit::window::Window, px: &[u32], w: u32, h: u32, r: [f32; 4], size: (u32, u32)) {
        let Ok(RawWindowHandle::Win32(k)) = win.window_handle().map(|h| h.as_raw()) else { return };
        // BI_BITFIELDS, top-down, RGBA byte order
        let info = Info { size: 40, w: w as i32, h: -(h as i32), planes: 1, bits: 32, comp: 3, bytes: 0, xppm: 0, yppm: 0, used: 0, important: 0, masks: [0xFF, 0xFF00, 0xFF_0000] };
        let (x, y, rw, rh) = (r[0] as i32, r[1] as i32, r[2] as i32, r[3] as i32);
        let (fw, fh) = (size.0 as i32, size.1 as i32);
        unsafe {
            let dc = GetDC(k.hwnd.get());
            if dc.is_null() { return; }
            const BLACKNESS: u32 = 0x42;
            const SRCCOPY: u32 = 0x00CC_0020;
            for b in [[0, 0, fw, y], [0, y + rh, fw, fh - y - rh], [0, y, x, rh], [x + rw, y, fw - x - rw, rh]] {
                if b[2] > 0 && b[3] > 0 { PatBlt(dc, b[0], b[1], b[2], b[3], BLACKNESS); }
            }
            SetStretchBltMode(dc, 4); // HALFTONE
            StretchDIBits(dc, x, y, rw, rh, 0, 0, w as i32, h as i32, px.as_ptr() as *const c_void, &info, 0, SRCCOPY);
            ReleaseDC(k.hwnd.get(), dc);
        }
    }
}
