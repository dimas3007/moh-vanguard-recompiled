//! Shows the finished GS frame in the window: picture shape (setting aspect), pillarbox or blurred
//! sides for 4:3 pictures (movies, loading art, menus without 3D), window screenshots for tests.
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
    fn gs_frame_is_3d() -> i32;
}

const SHADER: &str = r#"
struct P { taps: vec2<f32>, size: vec2<f32>, gain: vec4<f32> };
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
    return vec4<f32>(s / (p.taps.x * p.taps.y) * p.gain.x, 1.0);
}
"#;

#[repr(C)]
#[derive(Copy, Clone)]
struct P { taps: [f32; 2], size: [f32; 2], gain: [f32; 4] }

/// Largest rectangle of the given shape centred in w x h.
fn fit(w: u32, h: u32, aspect: f32) -> [f32; 4] {
    let (fw, fh) = (w as f32, h as f32);
    let (mut pw, mut ph) = (fw, (fw / aspect).round());
    if ph > fh { ph = fh; pw = (fh * aspect).round(); }
    if (pw - fw).abs() < 2.0 { pw = fw; }
    if (ph - fh).abs() < 2.0 { ph = fh; }
    [((fw - pw) * 0.5).floor(), ((fh - ph) * 0.5).floor(), pw, ph]
}

fn parse_aspect() -> Option<f32> {
    let s = gpu::cfg("aspect", "16:9");
    if s == "window" || s == "stretch" || s == "auto" { return None; }
    if let Some((a, b)) = s.split_once(':') {
        if let (Ok(a), Ok(b)) = (a.trim().parse::<f32>(), b.trim().parse::<f32>()) { if a > 0.0 && b > 0.0 { return Some((a / b).clamp(1.0, 4.0)); } }
    }
    s.parse::<f32>().ok().filter(|v| *v >= 1.0 && *v <= 4.0).or(Some(16.0 / 9.0))
}

/// Draws one frame into any target view.
pub struct Composer {
    gpu: Arc<Gpu>,
    bgl: wgpu::BindGroupLayout,
    layout: wgpu::PipelineLayout,
    module: wgpu::ShaderModule,
    pipes: Vec<(wgpu::TextureFormat, wgpu::RenderPipeline)>,
    smp: wgpu::Sampler,
    small: [wgpu::TextureView; 2],
    aspect: Option<f32>,
    blur: bool,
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
        let mk = |w, h| d.create_texture(&wgpu::TextureDescriptor {
            label: None, size: wgpu::Extent3d { width: w, height: h, depth_or_array_layers: 1 }, mip_level_count: 1, sample_count: 1,
            dimension: wgpu::TextureDimension::D2, format: wgpu::TextureFormat::Rgba8Unorm,
            usage: wgpu::TextureUsages::RENDER_ATTACHMENT | wgpu::TextureUsages::TEXTURE_BINDING, view_formats: &[],
        }).create_view(&Default::default());
        let small = [mk(64, 48), mk(20, 15)];
        Composer { bgl, layout, module, pipes: Vec::new(), smp, small, aspect: parse_aspect(), blur: gpu::cfg("sides", "blur") != "black", gpu }
    }

    /// Rectangle of the wide picture in a window.
    pub fn wide_rect(&self, w: u32, h: u32) -> [f32; 4] { fit(w, h, self.aspect.unwrap_or(w as f32 / h.max(1) as f32)) }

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

    fn bind(&self, src: &wgpu::TextureView, taps: [f32; 2], size: [f32; 2], gain: f32) -> wgpu::BindGroup {
        let d = &self.gpu.device;
        let b = d.create_buffer(&wgpu::BufferDescriptor { label: None, size: 32, usage: wgpu::BufferUsages::UNIFORM | wgpu::BufferUsages::COPY_DST, mapped_at_creation: false });
        let p = P { taps, size, gain: [gain; 4] };
        self.gpu.queue.write_buffer(&b, 0, unsafe { std::slice::from_raw_parts(&p as *const P as *const u8, 32) });
        d.create_bind_group(&wgpu::BindGroupDescriptor { label: None, layout: &self.bgl, entries: &[
            wgpu::BindGroupEntry { binding: 0, resource: wgpu::BindingResource::TextureView(src) },
            wgpu::BindGroupEntry { binding: 1, resource: wgpu::BindingResource::Sampler(&self.smp) },
            wgpu::BindGroupEntry { binding: 2, resource: b.as_entire_binding() }] })
    }

    /// `wide`: the frame has 3D content and is shown in the aspect setting, otherwise 4:3.
    pub fn draw(&mut self, enc: &mut wgpu::CommandEncoder, dst: &wgpu::TextureView, format: wgpu::TextureFormat, w: u32, h: u32,
                src: &wgpu::TextureView, sw: u32, sh: u32, wide: bool) {
        let area = self.wide_rect(w, h);
        let pic = if wide { area } else {
            let r = fit(area[2] as u32, area[3] as u32, 4.0 / 3.0);
            [area[0] + r[0], area[1] + r[1], r[2], r[3]]
        };
        let taps = |s: u32, d: f32| (s as f32 / d - 0.05).ceil().clamp(1.0, 8.0);
        let mut run = |c: &mut Self, view: &wgpu::TextureView, f, clear: bool, items: &[(wgpu::BindGroup, [f32; 4])]| {
            let p = c.pipe(f);
            let mut rp = enc.begin_render_pass(&wgpu::RenderPassDescriptor {
                label: None,
                color_attachments: &[Some(wgpu::RenderPassColorAttachment { view, resolve_target: None,
                    ops: wgpu::Operations { load: if clear { wgpu::LoadOp::Clear(wgpu::Color::BLACK) } else { wgpu::LoadOp::Load }, store: wgpu::StoreOp::Store } })],
                depth_stencil_attachment: None, timestamp_writes: None, occlusion_query_set: None,
            });
            rp.set_pipeline(&p);
            for (b, r) in items {
                rp.set_viewport(r[0], r[1], r[2], r[3], 0.0, 1.0);
                rp.set_bind_group(0, b, &[]);
                rp.draw(0..3, 0..1);
            }
        };
        let mut items = Vec::new();
        if self.blur && pic[2] + 2.0 < area[2] {
            let f = wgpu::TextureFormat::Rgba8Unorm;
            let small = self.small.clone();
            let b0 = self.bind(src, [8.0, 8.0], [64.0, 48.0], 1.0);
            run(self, &small[0], f, true, &[(b0, [0.0, 0.0, 64.0, 48.0])]);
            let b1 = self.bind(&small[0], [6.0, 6.0], [10.0, 7.5], 1.0);
            run(self, &small[1], f, true, &[(b1, [0.0, 0.0, 20.0, 15.0])]);
            // several offset taps hide the bilinear grid of the tiny picture
            items.push((self.bind(&small[1], [6.0, 6.0], [20.0, 15.0], 0.45), area));
        }
        items.push((self.bind(src, [taps(sw, pic[2]), taps(sh, pic[3])], [pic[2], pic[3]], 1.0), pic));
        run(self, dst, format, true, &items);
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
fn shot(c: &mut Composer, path: &str, w: u32, h: u32, src: &wgpu::TextureView, sw: u32, sh: u32, wide: bool) {
    let g = c.gpu.clone();
    let d = &g.device;
    let t = d.create_texture(&wgpu::TextureDescriptor {
        label: None, size: wgpu::Extent3d { width: w, height: h, depth_or_array_layers: 1 }, mip_level_count: 1, sample_count: 1,
        dimension: wgpu::TextureDimension::D2, format: wgpu::TextureFormat::Rgba8Unorm,
        usage: wgpu::TextureUsages::RENDER_ATTACHMENT | wgpu::TextureUsages::COPY_SRC, view_formats: &[],
    });
    let mut enc = d.create_command_encoder(&Default::default());
    c.draw(&mut enc, &t.create_view(&Default::default()), wgpu::TextureFormat::Rgba8Unorm, w, h, src, sw, sh, wide);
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
    shot(&mut c, &path, w.clamp(16, 8192), h.clamp(16, 8192), &s.view, s.tex.width(), s.tex.height(), unsafe { gs_frame_is_3d() } != 0);
    1
}

pub struct GpuState {
    pub window: Arc<Window>,
    gpu: Arc<Gpu>,
    surface: wgpu::Surface<'static>,
    config: wgpu::SurfaceConfiguration,
    comp: Composer,
    soft: wgpu::Texture,
    soft_view: wgpu::TextureView,
    buf: Vec<u32>,
    fb_cb: FrameCallback,
    shot_dir: Option<(String, f32, std::time::Instant, u32)>,
}

impl GpuState {
    pub fn new(window: Arc<Window>, fb_cb: FrameCallback) -> Self {
        let size = window.inner_size();
        let (gpu, surface) = gpu::create(Some(window.clone())).expect("no DX12 or Vulkan GPU found");
        let surface = surface.unwrap();
        let caps = surface.get_capabilities(&gpu.adapter);
        // Plain UNORM: GS colours are already display values.
        let format = caps.formats.iter().copied().find(|f| !f.is_srgb()).unwrap_or(caps.formats[0]);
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
        // MOH_WINDOW_SHOTS=<dir>[,<seconds>]: save what the window shows every few seconds (tests).
        let shot_dir = std::env::var("MOH_WINDOW_SHOTS").ok().filter(|s| !s.is_empty()).map(|s| {
            let (d, t) = s.rsplit_once(',').map(|(d, t)| (d.to_string(), t.parse().unwrap_or(5.0))).unwrap_or((s.clone(), 5.0));
            (d, t, std::time::Instant::now(), 0)
        });
        let s = GpuState { comp: Composer::new(gpu.clone()), window, gpu, surface, config, soft, soft_view, buf: vec![0; (SOFT_W * SOFT_H) as usize], fb_cb, shot_dir };
        s.publish_size();
        s
    }

    /// Tell the GS renderer how large the picture is (scale = window).
    fn publish_size(&self) {
        let r = self.comp.wide_rect(self.config.width, self.config.height);
        gs_hw::WANT_W.store(r[2] as u32, Relaxed);
        gs_hw::WANT_H.store(r[3] as u32, Relaxed);
    }

    pub fn resize(&mut self, w: u32, h: u32) {
        if w == 0 || h == 0 { return; }
        self.config.width = w;
        self.config.height = h;
        self.surface.configure(&self.gpu.device, &self.config);
        self.publish_size();
    }

    pub fn render(&mut self) {
        let hw = if unsafe { gs_hw_active() } != 0 { gs_hw::SHOWN.lock().unwrap().clone() } else { None };
        let (view, sw, sh) = match &hw {
            Some(s) => (s.view.clone(), s.tex.width(), s.tex.height()),
            None => {
                let (mut w, mut h) = (0i32, 0i32);
                (self.fb_cb)(self.buf.as_mut_ptr(), &mut w, &mut h);
                self.gpu.queue.write_texture(self.soft.as_image_copy(),
                    unsafe { std::slice::from_raw_parts(self.buf.as_ptr() as *const u8, self.buf.len() * 4) },
                    wgpu::TexelCopyBufferLayout { offset: 0, bytes_per_row: Some(SOFT_W * 4), rows_per_image: None },
                    wgpu::Extent3d { width: SOFT_W, height: SOFT_H, depth_or_array_layers: 1 });
                (self.soft_view.clone(), SOFT_W, SOFT_H)
            }
        };
        let wide = unsafe { gs_frame_is_3d() } != 0;
        let frame = match self.surface.get_current_texture() {
            Ok(f) => f,
            Err(_) => { self.surface.configure(&self.gpu.device, &self.config); return; }
        };
        let (w, h) = (self.config.width, self.config.height);
        let mut enc = self.gpu.device.create_command_encoder(&Default::default());
        self.comp.draw(&mut enc, &frame.texture.create_view(&Default::default()), self.config.format, w, h, &view, sw, sh, wide);
        self.gpu.queue.submit(std::iter::once(enc.finish()));
        frame.present();

        let mut path = SHOT.lock().unwrap().take();
        if let Some((dir, every, last, n)) = &mut self.shot_dir {
            if last.elapsed().as_secs_f32() >= *every { *last = std::time::Instant::now(); path = Some(format!("{}/w{:04}.ppm", dir, n)); *n += 1; }
        }
        if let Some(p) = path { shot(&mut self.comp, &p, w, h, &view, sw, sh, wide); }
    }
}
