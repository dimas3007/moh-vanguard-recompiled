use std::collections::HashMap;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use winit::application::ApplicationHandler;
use winit::dpi::PhysicalSize;
use winit::event::{DeviceEvent, DeviceId, ElementState, MouseButton, MouseScrollDelta, WindowEvent};
use winit::event_loop::{ActiveEventLoop, ControlFlow, EventLoop};
use winit::keyboard::{KeyCode, PhysicalKey};
use winit::window::{CursorGrabMode, Fullscreen, Window, WindowId};

#[repr(C)]
pub struct MohFpsInput {
    pub mouse_dx: f32,
    pub mouse_dy: f32,
    pub sensitivity_hip: f32,
    pub sensitivity_ads: f32,
    pub raw_aim_active: i32,
    pub pad_buttons: u16,
    pub lx: f32,
    pub ly: f32,
    pub rx: f32,
    pub ry: f32,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct GsGpuVertex {
    pub x: f32,
    pub y: f32,
    pub z: f32,
    pub u: f32,
    pub v: f32,
    pub rgba: u32,
}

#[repr(C)]
#[derive(Copy, Clone)]
pub struct GsGpuCmd {
    pub first_vertex: u32,
    pub vertex_count: u32,
    pub tbp: u32,
    pub tbw: u32,
    pub psm: u32,
    pub tw: u32,
    pub th: u32,
    pub cbp: u32,
    pub tcc: u32,
    pub tfx: u32,
    pub flags: u32,
    pub alpha_lo: u32,
    pub alpha_fix: u32,
    pub test_lo: u32,
    pub sc_x0: i32,
    pub sc_y0: i32,
    pub sc_x1: i32,
    pub sc_y1: i32,
    pub vram_gen: u32,
}

extern "C" {
    /// hle/input.c: 1 while the game polls the player's controls (in a level, not paused).
    fn moh_input_in_gameplay() -> i32;
    fn gs_set_gpu_mode(enabled: i32);
    fn gs_gpu_acquire_frame(
        out_vtx: *mut *const GsGpuVertex,
        out_vtx_cnt: *mut u32,
        out_cmd: *mut *const GsGpuCmd,
        out_cmd_cnt: *mut u32,
    );
    fn gs_gpu_release_frame();
    fn gs_decode_texture_rgba(
        tbp: u32,
        tbw: u32,
        psm: u32,
        tw: u32,
        th: u32,
        cbp: u32,
        out_rgba: *mut u32,
    );
    fn gs_gpu_get_tex_pixels(snap_id: u32, out_w: *mut u32, out_h: *mut u32) -> *const u32;
}

type FrameCallback = extern "C" fn(out_rgba: *mut u32, out_w: *mut i32, out_h: *mut i32);

static RUNNING: AtomicBool = AtomicBool::new(false);

#[repr(C)]
#[derive(Copy, Clone)]
struct DrawUniform {
    aspect_scale: f32, // (4/3) / (win_w/win_h) for aspect-correct 2D UI on 16:9
    flags: u32,        // bit0=textured, bit1=abe, bit2=is_3d_tri, bit3=ate
    tcc: u32,          // 0=RGB, 1=RGBA
    tfx: u32,          // 0=MODULATE, 1=DECAL
    test_lo: u32,      // TEST_1 low 32 bits (ATST, AREF)
    alpha_fix: u32,    // ALPHA_1 FIX (0..255)
    alpha_c_sel: u32,  // ALPHA_1 C selector (0=As, 1=Ad, 2=FIX)
    _pad: u32,
}

const UNIFORM_STRIDE: usize = 256;
const MAX_DRAW_CMDS: usize = 4096;
const MAX_VERTICES: usize = 262144;

const SHADER_WGSL: &str = r#"
struct DrawUniform {
    aspect_scale: f32,
    flags: u32,
    tcc: u32,
    tfx: u32,
    test_lo: u32,
    alpha_fix: u32,
    alpha_c_sel: u32,
    _pad: u32,
};

@group(0) @binding(0) var<uniform> u: DrawUniform;
@group(1) @binding(0) var tex_map: texture_2d<f32>;
@group(1) @binding(1) var tex_samp: sampler;

struct VsIn {
    @location(0) pos: vec3<f32>,
    @location(1) uv: vec2<f32>,
    @location(2) rgba: u32,
};

struct VsOut {
    @builtin(position) clip_pos: vec4<f32>,
    @location(0) uv: vec2<f32>,
    @location(1) vcol: vec4<f32>, // 0..255 range
};

@vertex
fn vs_main(in: VsIn) -> VsOut {
    var out: VsOut;
    var nx = (in.pos.x / 320.0) - 1.0;
    let ny = 1.0 - (in.pos.y / 224.0);

    // 3D triangles fill full 16:9 widescreen; 2D UI/fonts stay aspect-correct (no stretching!)
    let is_3d = (u.flags & 4u) != 0u;
    if (!is_3d) {
        nx = nx * u.aspect_scale;
    }

    out.clip_pos = vec4<f32>(nx, ny, clamp(in.pos.z, 0.0, 1.0), 1.0);
    out.uv = in.uv;
    let r = f32(in.rgba & 0xFFu);
    let g = f32((in.rgba >> 8u) & 0xFFu);
    let b = f32((in.rgba >> 16u) & 0xFFu);
    let a = f32((in.rgba >> 24u) & 0xFFu);
    out.vcol = vec4<f32>(r, g, b, a);
    return out;
}

@fragment
fn fs_main(in: VsOut) -> @location(0) vec4<f32> {
    var sr = in.vcol.r;
    var sg = in.vcol.g;
    var sb = in.vcol.b;
    var sa = in.vcol.a;

    if ((u.flags & 1u) != 0u) {
        let tc = textureSample(tex_map, tex_samp, in.uv) * 255.0;
        let ta = select(128.0, tc.a, u.tcc != 0u);
        if (u.tfx == 1u) {
            // DECAL
            sr = tc.r;
            sg = tc.g;
            sb = tc.b;
            sa = ta;
        } else {
            // PS2 MODULATE: (tex * vcol) / 128
            sr = min((tc.r * sr) / 128.0, 255.0);
            sg = min((tc.g * sg) / 128.0, 255.0);
            sb = min((tc.b * sb) / 128.0, 255.0);
            if (u.tcc != 0u) {
                sa = min((ta * sa) / 128.0, 255.0);
            }
        }
    }

    // PS2 Alpha Test (TEST_1 ATE bit 0, ATST bits 1..3, AREF bits 4..11)
    if ((u.flags & 8u) != 0u) {
        let atst = (u.test_lo >> 1u) & 7u;
        let aref = f32((u.test_lo >> 4u) & 0xFFu);
        var apass = true;
        if (atst == 0u) { apass = false; }
        else if (atst == 2u) { apass = sa < aref; }
        else if (atst == 3u) { apass = sa <= aref; }
        else if (atst == 4u) { apass = abs(sa - aref) < 0.5; }
        else if (atst == 5u) { apass = sa >= aref; }
        else if (atst == 6u) { apass = sa > aref; }
        else if (atst == 7u) { apass = abs(sa - aref) >= 0.5; }
        if (!apass) {
            discard;
        }
    }

    var blend_a = clamp(sa / 128.0, 0.0, 1.0);
    if (u.alpha_c_sel == 2u) {
        blend_a = clamp(f32(u.alpha_fix) / 128.0, 0.0, 1.0);
    }
    return vec4<f32>(sr / 255.0, sg / 255.0, sb / 255.0, blend_a);
}
"#;

#[derive(Hash, Eq, PartialEq, Clone, Copy)]
struct TexKey {
    snap_id: u32,
    tbp: u32,
    psm: u32,
    tw: u32,
    th: u32,
    cbp: u32,
}

struct CachedTex {
    _texture: wgpu::Texture,
    bind_group: wgpu::BindGroup,
}

/// Software presentation: the C GS rasterizer's displayed framebuffer (snapshotted at each
/// DISPFB2 flip) uploaded as a texture and scaled to the window. Every GS feature the software
/// rasterizer handles (render-to-texture, masks, fades) shows up, unlike the GPU draw list.
const SOFT_W: u32 = 640;
const SOFT_H: u32 = 448;
const SOFT_SHADER_WGSL: &str = r#"
struct VsOut {
    @builtin(position) pos: vec4<f32>,
    @location(0) uv: vec2<f32>,
};
@vertex
fn vs_main(@builtin(vertex_index) vi: u32) -> VsOut {
    var p = array<vec2<f32>, 3>(vec2<f32>(-1.0, -1.0), vec2<f32>(3.0, -1.0), vec2<f32>(-1.0, 3.0));
    var o: VsOut;
    o.pos = vec4<f32>(p[vi], 0.0, 1.0);
    o.uv = vec2<f32>((p[vi].x + 1.0) * 0.5, (1.0 - p[vi].y) * 0.5);
    return o;
}
@group(0) @binding(0) var fb_tex: texture_2d<f32>;
@group(0) @binding(1) var fb_smp: sampler;
@fragment
fn fs_main(in: VsOut) -> @location(0) vec4<f32> {
    return vec4<f32>(textureSample(fb_tex, fb_smp, in.uv).rgb, 1.0);
}
"#;

struct SoftPresent {
    pipe: wgpu::RenderPipeline,
    tex: wgpu::Texture,
    bg: wgpu::BindGroup,
    buf: Vec<u32>,
    fb_cb: FrameCallback,
}

impl SoftPresent {
    fn new(device: &wgpu::Device, format: wgpu::TextureFormat, fb_cb: FrameCallback) -> Self {
        let tex = device.create_texture(&wgpu::TextureDescriptor {
            label: Some("soft_fb_tex"),
            size: wgpu::Extent3d { width: SOFT_W, height: SOFT_H, depth_or_array_layers: 1 },
            mip_level_count: 1,
            sample_count: 1,
            dimension: wgpu::TextureDimension::D2,
            format: wgpu::TextureFormat::Rgba8Unorm,
            usage: wgpu::TextureUsages::TEXTURE_BINDING | wgpu::TextureUsages::COPY_DST,
            view_formats: &[],
        });
        let view = tex.create_view(&wgpu::TextureViewDescriptor::default());
        let smp = device.create_sampler(&wgpu::SamplerDescriptor {
            label: Some("soft_fb_smp"),
            mag_filter: wgpu::FilterMode::Linear,
            min_filter: wgpu::FilterMode::Linear,
            ..Default::default()
        });
        let bgl = device.create_bind_group_layout(&wgpu::BindGroupLayoutDescriptor {
            label: Some("soft_bgl"),
            entries: &[
                wgpu::BindGroupLayoutEntry {
                    binding: 0,
                    visibility: wgpu::ShaderStages::FRAGMENT,
                    ty: wgpu::BindingType::Texture {
                        sample_type: wgpu::TextureSampleType::Float { filterable: true },
                        view_dimension: wgpu::TextureViewDimension::D2,
                        multisampled: false,
                    },
                    count: None,
                },
                wgpu::BindGroupLayoutEntry {
                    binding: 1,
                    visibility: wgpu::ShaderStages::FRAGMENT,
                    ty: wgpu::BindingType::Sampler(wgpu::SamplerBindingType::Filtering),
                    count: None,
                },
            ],
        });
        let bg = device.create_bind_group(&wgpu::BindGroupDescriptor {
            label: Some("soft_bg"),
            layout: &bgl,
            entries: &[
                wgpu::BindGroupEntry { binding: 0, resource: wgpu::BindingResource::TextureView(&view) },
                wgpu::BindGroupEntry { binding: 1, resource: wgpu::BindingResource::Sampler(&smp) },
            ],
        });
        let shader = device.create_shader_module(wgpu::ShaderModuleDescriptor {
            label: Some("soft_shader"),
            source: wgpu::ShaderSource::Wgsl(SOFT_SHADER_WGSL.into()),
        });
        let pl = device.create_pipeline_layout(&wgpu::PipelineLayoutDescriptor {
            label: Some("soft_pl"),
            bind_group_layouts: &[&bgl],
            push_constant_ranges: &[],
        });
        let pipe = device.create_render_pipeline(&wgpu::RenderPipelineDescriptor {
            label: Some("soft_pipe"),
            layout: Some(&pl),
            vertex: wgpu::VertexState {
                module: &shader,
                entry_point: Some("vs_main"),
                buffers: &[],
                compilation_options: Default::default(),
            },
            fragment: Some(wgpu::FragmentState {
                module: &shader,
                entry_point: Some("fs_main"),
                targets: &[Some(wgpu::ColorTargetState {
                    format,
                    blend: Some(wgpu::BlendState::REPLACE),
                    write_mask: wgpu::ColorWrites::ALL,
                })],
                compilation_options: Default::default(),
            }),
            primitive: wgpu::PrimitiveState::default(),
            depth_stencil: None,
            multisample: wgpu::MultisampleState::default(),
            multiview: None,
            cache: None,
        });
        Self { pipe, tex, bg, buf: vec![0u32; (SOFT_W * SOFT_H) as usize], fb_cb }
    }
}

struct GpuState {
    window: Arc<Window>,
    surface: wgpu::Surface<'static>,
    device: wgpu::Device,
    queue: wgpu::Queue,
    config: wgpu::SurfaceConfiguration,
    pipe_opaque: wgpu::RenderPipeline,
    pipe_alpha: wgpu::RenderPipeline,
    pipe_add: wgpu::RenderPipeline,
    _uniform_bgl: wgpu::BindGroupLayout,
    tex_bgl: wgpu::BindGroupLayout,
    uniform_buf: wgpu::Buffer,
    uniform_bg: wgpu::BindGroup,
    uniform_staging: Vec<u8>,
    vtx_buf: wgpu::Buffer,
    sampler: wgpu::Sampler,
    white_bg: wgpu::BindGroup,
    tex_cache: HashMap<TexKey, CachedTex>,
    tex_decode_buf: Vec<u32>,
    capture_path: Option<String>,
    capture_nonempty_frames: u32,
    capture_done: bool,
    soft: Option<SoftPresent>,
}

impl GpuState {
    fn create_pipeline(
        device: &wgpu::Device,
        layout: &wgpu::PipelineLayout,
        shader: &wgpu::ShaderModule,
        format: wgpu::TextureFormat,
        blend: wgpu::BlendState,
        label: &str,
    ) -> wgpu::RenderPipeline {
        device.create_render_pipeline(&wgpu::RenderPipelineDescriptor {
            label: Some(label),
            layout: Some(layout),
            vertex: wgpu::VertexState {
                module: shader,
                entry_point: Some("vs_main"),
                buffers: &[wgpu::VertexBufferLayout {
                    array_stride: std::mem::size_of::<GsGpuVertex>() as wgpu::BufferAddress,
                    step_mode: wgpu::VertexStepMode::Vertex,
                    attributes: &[
                        wgpu::VertexAttribute {
                            format: wgpu::VertexFormat::Float32x3,
                            offset: 0,
                            shader_location: 0,
                        },
                        wgpu::VertexAttribute {
                            format: wgpu::VertexFormat::Float32x2,
                            offset: 12,
                            shader_location: 1,
                        },
                        wgpu::VertexAttribute {
                            format: wgpu::VertexFormat::Uint32,
                            offset: 20,
                            shader_location: 2,
                        },
                    ],
                }],
                compilation_options: Default::default(),
            },
            fragment: Some(wgpu::FragmentState {
                module: shader,
                entry_point: Some("fs_main"),
                targets: &[Some(wgpu::ColorTargetState {
                    format,
                    blend: Some(blend),
                    write_mask: wgpu::ColorWrites::ALL,
                })],
                compilation_options: Default::default(),
            }),
            primitive: wgpu::PrimitiveState {
                topology: wgpu::PrimitiveTopology::TriangleList,
                cull_mode: None,
                ..Default::default()
            },
            depth_stencil: None,
            multisample: wgpu::MultisampleState::default(),
            multiview: None,
            cache: None,
        })
    }

    fn new(window: Arc<Window>, fb_cb: FrameCallback, soft_mode: bool) -> Self {
        let size = window.inner_size();
        let instance = wgpu::Instance::new(&wgpu::InstanceDescriptor {
            backends: wgpu::Backends::PRIMARY, // Direct3D 12 / Vulkan on Windows, Metal on macOS
            ..Default::default()
        });
        let surface = instance.create_surface(window.clone()).expect("wgpu create_surface");
        let adapter = pollster::block_on(instance.request_adapter(&wgpu::RequestAdapterOptions {
            power_preference: wgpu::PowerPreference::HighPerformance,
            compatible_surface: Some(&surface),
            force_fallback_adapter: false,
        }))
        .expect("No DX12/Vulkan/Metal GPU adapter found");

        let info = adapter.get_info();
        println!(
            "[RENDER] Native Hardware GPU: {} ({:?}) @ {}x{} (16:9 Full HD)",
            info.name, info.backend, size.width, size.height
        );

        let (device, queue) = pollster::block_on(adapter.request_device(
            &wgpu::DeviceDescriptor {
                label: Some("moh_hd_device"),
                required_features: wgpu::Features::empty(),
                required_limits: wgpu::Limits::downlevel_defaults(),
                memory_hints: Default::default(),
            },
            None,
        ))
        .expect("wgpu request_device");

        device.on_uncaptured_error(Box::new(|err| {
            let msg = format!("\n=== [WGPU ERROR] ===\n{:?}\n", err);
            eprintln!("{}", msg);
            if let Ok(mut p) = std::env::current_exe() {
                p.set_file_name("crash.log");
                if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(p) {
                    use std::io::Write;
                    let _ = f.write_all(msg.as_bytes());
                }
            }
        }));

        let caps = surface.get_capabilities(&adapter);
        let format = caps
            .formats
            .iter()
            .copied()
            .find(|f| !f.is_srgb()) // Linear UNORM matches PS2 GS gamma directly without washing out colors
            .unwrap_or(caps.formats[0]);

        let config = wgpu::SurfaceConfiguration {
            usage: wgpu::TextureUsages::RENDER_ATTACHMENT,
            format,
            width: size.width.max(1),
            height: size.height.max(1),
            present_mode: wgpu::PresentMode::Fifo, // vsync: the game runs on its own thread, the window must not spin a core
            alpha_mode: caps.alpha_modes[0],
            view_formats: vec![],
            desired_maximum_frame_latency: 2,
        };
        surface.configure(&device, &config);

        let uniform_bgl = device.create_bind_group_layout(&wgpu::BindGroupLayoutDescriptor {
            label: Some("uniform_bgl"),
            entries: &[wgpu::BindGroupLayoutEntry {
                binding: 0,
                visibility: wgpu::ShaderStages::VERTEX_FRAGMENT,
                ty: wgpu::BindingType::Buffer {
                    ty: wgpu::BufferBindingType::Uniform,
                    has_dynamic_offset: true,
                    min_binding_size: wgpu::BufferSize::new(std::mem::size_of::<DrawUniform>() as u64),
                },
                count: None,
            }],
        });

        let tex_bgl = device.create_bind_group_layout(&wgpu::BindGroupLayoutDescriptor {
            label: Some("tex_bgl"),
            entries: &[
                wgpu::BindGroupLayoutEntry {
                    binding: 0,
                    visibility: wgpu::ShaderStages::FRAGMENT,
                    ty: wgpu::BindingType::Texture {
                        sample_type: wgpu::TextureSampleType::Float { filterable: true },
                        view_dimension: wgpu::TextureViewDimension::D2,
                        multisampled: false,
                    },
                    count: None,
                },
                wgpu::BindGroupLayoutEntry {
                    binding: 1,
                    visibility: wgpu::ShaderStages::FRAGMENT,
                    ty: wgpu::BindingType::Sampler(wgpu::SamplerBindingType::Filtering),
                    count: None,
                },
            ],
        });

        let uniform_buf = device.create_buffer(&wgpu::BufferDescriptor {
            label: Some("draw_uniform_buf"),
            size: (MAX_DRAW_CMDS * UNIFORM_STRIDE) as u64,
            usage: wgpu::BufferUsages::UNIFORM | wgpu::BufferUsages::COPY_DST,
            mapped_at_creation: false,
        });
        let uniform_bg = device.create_bind_group(&wgpu::BindGroupDescriptor {
            label: Some("draw_uniform_bg"),
            layout: &uniform_bgl,
            entries: &[wgpu::BindGroupEntry {
                binding: 0,
                resource: wgpu::BindingResource::Buffer(wgpu::BufferBinding {
                    buffer: &uniform_buf,
                    offset: 0,
                    size: wgpu::BufferSize::new(std::mem::size_of::<DrawUniform>() as u64),
                }),
            }],
        });

        let vtx_buf = device.create_buffer(&wgpu::BufferDescriptor {
            label: Some("gs_vtx_buf"),
            size: (MAX_VERTICES * std::mem::size_of::<GsGpuVertex>()) as u64,
            usage: wgpu::BufferUsages::VERTEX | wgpu::BufferUsages::COPY_DST,
            mapped_at_creation: false,
        });

        let sampler = device.create_sampler(&wgpu::SamplerDescriptor {
            label: Some("gs_tex_sampler"),
            address_mode_u: wgpu::AddressMode::Repeat,
            address_mode_v: wgpu::AddressMode::Repeat,
            mag_filter: wgpu::FilterMode::Linear,
            min_filter: wgpu::FilterMode::Linear,
            ..Default::default()
        });

        let white_tex = device.create_texture(&wgpu::TextureDescriptor {
            label: Some("white_1x1"),
            size: wgpu::Extent3d { width: 1, height: 1, depth_or_array_layers: 1 },
            mip_level_count: 1,
            sample_count: 1,
            dimension: wgpu::TextureDimension::D2,
            format: wgpu::TextureFormat::Rgba8Unorm,
            usage: wgpu::TextureUsages::TEXTURE_BINDING | wgpu::TextureUsages::COPY_DST,
            view_formats: &[],
        });
        queue.write_texture(
            wgpu::TexelCopyTextureInfo {
                texture: &white_tex,
                mip_level: 0,
                origin: wgpu::Origin3d::ZERO,
                aspect: wgpu::TextureAspect::All,
            },
            &[255u8, 255, 255, 255],
            wgpu::TexelCopyBufferLayout { offset: 0, bytes_per_row: Some(4), rows_per_image: Some(1) },
            wgpu::Extent3d { width: 1, height: 1, depth_or_array_layers: 1 },
        );
        let white_view = white_tex.create_view(&wgpu::TextureViewDescriptor::default());
        let white_bg = device.create_bind_group(&wgpu::BindGroupDescriptor {
            label: Some("white_bg"),
            layout: &tex_bgl,
            entries: &[
                wgpu::BindGroupEntry { binding: 0, resource: wgpu::BindingResource::TextureView(&white_view) },
                wgpu::BindGroupEntry { binding: 1, resource: wgpu::BindingResource::Sampler(&sampler) },
            ],
        });

        let shader = device.create_shader_module(wgpu::ShaderModuleDescriptor {
            label: Some("gs_hd_shader"),
            source: wgpu::ShaderSource::Wgsl(SHADER_WGSL.into()),
        });
        let pl = device.create_pipeline_layout(&wgpu::PipelineLayoutDescriptor {
            label: Some("gs_hd_pl"),
            bind_group_layouts: &[&uniform_bgl, &tex_bgl],
            push_constant_ranges: &[],
        });

        let pipe_opaque = Self::create_pipeline(&device, &pl, &shader, format, wgpu::BlendState::REPLACE, "pipe_opaque");
        let pipe_alpha = Self::create_pipeline(
            &device,
            &pl,
            &shader,
            format,
            wgpu::BlendState::ALPHA_BLENDING,
            "pipe_alpha",
        );
        let pipe_add = Self::create_pipeline(
            &device,
            &pl,
            &shader,
            format,
            wgpu::BlendState {
                color: wgpu::BlendComponent {
                    src_factor: wgpu::BlendFactor::SrcAlpha,
                    dst_factor: wgpu::BlendFactor::One,
                    operation: wgpu::BlendOperation::Add,
                },
                alpha: wgpu::BlendComponent::OVER,
            },
            "pipe_add",
        );

        let soft = if soft_mode { Some(SoftPresent::new(&device, format, fb_cb)) } else { None };
        Self {
            window,
            surface,
            device,
            queue,
            config,
            pipe_opaque,
            pipe_alpha,
            pipe_add,
            _uniform_bgl: uniform_bgl,
            tex_bgl,
            uniform_buf,
            uniform_bg,
            uniform_staging: vec![0u8; MAX_DRAW_CMDS * UNIFORM_STRIDE],
            vtx_buf,
            sampler,
            white_bg,
            tex_cache: HashMap::new(),
            tex_decode_buf: vec![0u32; 1024 * 1024],
            capture_path: std::env::var("MOH_GPU_CAPTURE").ok().filter(|s| !s.is_empty()),
            capture_nonempty_frames: 0,
            capture_done: false,
            soft,
        }
    }

    fn record_draw_commands<'a>(
        &'a self,
        rp: &mut wgpu::RenderPass<'a>,
        cmds_slice: &[GsGpuCmd],
        tex_keys: &[Option<TexKey>],
        surf_w: u32,
        surf_h: u32,
        aspect_scale: f32,
    ) {
        let fw = surf_w as f32;
        let fh = surf_h as f32;
        rp.set_vertex_buffer(0, self.vtx_buf.slice(..));

        for (i, cmd) in cmds_slice.iter().enumerate() {
            if cmd.vertex_count == 0 {
                continue;
            }
            let is_3d = (cmd.flags & 4) != 0;
            if cmd.sc_x1 > cmd.sc_x0 && cmd.sc_y1 > cmd.sc_y0 {
                let map_x = |px: i32| -> u32 {
                    let u = (px as f32) / 640.0;
                    let sx = if is_3d {
                        u * fw
                    } else {
                        (0.5 + (u - 0.5) * aspect_scale) * fw
                    };
                    sx.clamp(0.0, fw) as u32
                };
                let sx0 = map_x(cmd.sc_x0).min(surf_w.saturating_sub(1));
                let sx1 = map_x(cmd.sc_x1 + 1).clamp(sx0 + 1, surf_w);
                let sy0 = (((cmd.sc_y0 as f32) / 448.0) * fh).clamp(0.0, fh) as u32;
                let sy0 = sy0.min(surf_h.saturating_sub(1));
                let sy1 = ((((cmd.sc_y1 + 1) as f32) / 448.0) * fh).clamp(0.0, fh) as u32;
                let sy1 = sy1.clamp(sy0 + 1, surf_h);
                rp.set_scissor_rect(sx0, sy0, sx1 - sx0, sy1 - sy0);
            } else {
                rp.set_scissor_rect(0, 0, surf_w, surf_h);
            }

            let abe = (cmd.flags & 2) != 0;
            let b_sel = (cmd.alpha_lo >> 2) & 3;
            let d_sel = (cmd.alpha_lo >> 6) & 3;
            if !abe {
                rp.set_pipeline(&self.pipe_opaque);
            } else if b_sel == 2 && d_sel == 1 {
                rp.set_pipeline(&self.pipe_add);
            } else {
                rp.set_pipeline(&self.pipe_alpha);
            }
            rp.set_bind_group(0, &self.uniform_bg, &[(i * UNIFORM_STRIDE) as u32]);
            if let Some(key) = &tex_keys[i] {
                if let Some(ct) = self.tex_cache.get(key) {
                    rp.set_bind_group(1, &ct.bind_group, &[]);
                } else {
                    rp.set_bind_group(1, &self.white_bg, &[]);
                }
            } else {
                rp.set_bind_group(1, &self.white_bg, &[]);
            }
            let end_v = cmd.first_vertex.saturating_add(cmd.vertex_count).min(MAX_VERTICES as u32);
            if end_v > cmd.first_vertex {
                rp.draw(cmd.first_vertex..end_v, 0..1);
            }
        }
    }

    fn save_gpu_capture(&self, path: &str, cmds_slice: &[GsGpuCmd], tex_keys: &[Option<TexKey>], aspect_scale: f32) {
        let w = self.config.width.max(1);
        let h = self.config.height.max(1);
        let tex = self.device.create_texture(&wgpu::TextureDescriptor {
            label: Some("gpu_capture_tex"),
            size: wgpu::Extent3d { width: w, height: h, depth_or_array_layers: 1 },
            mip_level_count: 1,
            sample_count: 1,
            dimension: wgpu::TextureDimension::D2,
            format: self.config.format,
            usage: wgpu::TextureUsages::RENDER_ATTACHMENT | wgpu::TextureUsages::COPY_SRC,
            view_formats: &[],
        });
        let view = tex.create_view(&wgpu::TextureViewDescriptor::default());
        let unpadded_bpr = w * 4;
        let align = wgpu::COPY_BYTES_PER_ROW_ALIGNMENT;
        let padded_bpr = ((unpadded_bpr + align - 1) / align) * align;
        let read_buf = self.device.create_buffer(&wgpu::BufferDescriptor {
            label: Some("gpu_capture_readbuf"),
            size: (padded_bpr * h) as u64,
            usage: wgpu::BufferUsages::COPY_DST | wgpu::BufferUsages::MAP_READ,
            mapped_at_creation: false,
        });

        let mut enc = self.device.create_command_encoder(&wgpu::CommandEncoderDescriptor::default());
        {
            let mut rp = enc.begin_render_pass(&wgpu::RenderPassDescriptor {
                label: Some("gs_hd_capture_pass"),
                color_attachments: &[Some(wgpu::RenderPassColorAttachment {
                    view: &view,
                    resolve_target: None,
                    ops: wgpu::Operations {
                        load: wgpu::LoadOp::Clear(wgpu::Color::BLACK),
                        store: wgpu::StoreOp::Store,
                    },
                })],
                depth_stencil_attachment: None,
                timestamp_writes: None,
                occlusion_query_set: None,
            });
            self.record_draw_commands(&mut rp, cmds_slice, tex_keys, w, h, aspect_scale);
        }
        enc.copy_texture_to_buffer(
            wgpu::TexelCopyTextureInfo {
                texture: &tex,
                mip_level: 0,
                origin: wgpu::Origin3d::ZERO,
                aspect: wgpu::TextureAspect::All,
            },
            wgpu::TexelCopyBufferInfo {
                buffer: &read_buf,
                layout: wgpu::TexelCopyBufferLayout {
                    offset: 0,
                    bytes_per_row: Some(padded_bpr),
                    rows_per_image: Some(h),
                },
            },
            wgpu::Extent3d { width: w, height: h, depth_or_array_layers: 1 },
        );
        self.queue.submit(std::iter::once(enc.finish()));

        let slice = read_buf.slice(..);
        let (tx, rx) = std::sync::mpsc::channel();
        slice.map_async(wgpu::MapMode::Read, move |res| {
            let _ = tx.send(res);
        });
        self.device.poll(wgpu::Maintain::Wait);
        if let Ok(Ok(())) = rx.recv() {
            let data = slice.get_mapped_range();
            let is_bgra = matches!(
                self.config.format,
                wgpu::TextureFormat::Bgra8Unorm | wgpu::TextureFormat::Bgra8UnormSrgb
            );
            let mut rgb = Vec::with_capacity((w * h * 3) as usize);
            for y in 0..h {
                let row = &data[(y * padded_bpr) as usize..(y * padded_bpr + unpadded_bpr) as usize];
                for px in row.chunks_exact(4) {
                    if is_bgra {
                        rgb.push(px[2]);
                        rgb.push(px[1]);
                        rgb.push(px[0]);
                    } else {
                        rgb.push(px[0]);
                        rgb.push(px[1]);
                        rgb.push(px[2]);
                    }
                }
            }
            drop(data);
            read_buf.unmap();
            if let Ok(mut f) = std::fs::File::create(path) {
                use std::io::Write;
                let _ = write!(f, "P6\n{} {}\n255\n", w, h);
                let _ = f.write_all(&rgb);
                println!("[RENDER] Saved native GPU capture {}x{} to {} (cmds={})", w, h, path, cmds_slice.len());
            }
        }
    }

    fn resize(&mut self, w: u32, h: u32) {
        if w > 0 && h > 0 {
            self.config.width = w;
            self.config.height = h;
            self.surface.configure(&self.device, &self.config);
        }
    }

    fn get_or_upload_tex(&mut self, cmd: &GsGpuCmd) -> TexKey {
        let tw = cmd.tw.clamp(1, 1024);
        let th = cmd.th.clamp(1, 1024);
        let key = TexKey {
            snap_id: cmd.vram_gen,
            tbp: cmd.tbp,
            psm: cmd.psm,
            tw,
            th,
            cbp: cmd.cbp,
        };
        if !self.tex_cache.contains_key(&key) {
            let mut sw: u32 = tw;
            let mut sh: u32 = th;
            let snap_ptr = unsafe { gs_gpu_get_tex_pixels(cmd.vram_gen, &mut sw, &mut sh) };
            let (use_w, use_h, bytes): (u32, u32, &[u8]) = if !snap_ptr.is_null() && sw > 0 && sh > 0 {
                let px_cnt = (sw * sh) as usize;
                (sw, sh, unsafe { std::slice::from_raw_parts(snap_ptr as *const u8, px_cnt * 4) })
            } else {
                let px_cnt = (tw * th) as usize;
                if self.tex_decode_buf.len() < px_cnt {
                    self.tex_decode_buf.resize(px_cnt, 0);
                }
                unsafe {
                    gs_decode_texture_rgba(
                        cmd.tbp, cmd.tbw, cmd.psm, tw, th, cmd.cbp,
                        self.tex_decode_buf.as_mut_ptr(),
                    );
                }
                (tw, th, unsafe {
                    std::slice::from_raw_parts(self.tex_decode_buf.as_ptr() as *const u8, px_cnt * 4)
                })
            };
            if self.tex_cache.len() > 192 {
                self.tex_cache.clear();
            }
            let texture = self.device.create_texture(&wgpu::TextureDescriptor {
                label: Some("gs_cached_tex"),
                size: wgpu::Extent3d { width: use_w, height: use_h, depth_or_array_layers: 1 },
                mip_level_count: 1,
                sample_count: 1,
                dimension: wgpu::TextureDimension::D2,
                format: wgpu::TextureFormat::Rgba8Unorm,
                usage: wgpu::TextureUsages::TEXTURE_BINDING | wgpu::TextureUsages::COPY_DST,
                view_formats: &[],
            });
            self.queue.write_texture(
                wgpu::TexelCopyTextureInfo {
                    texture: &texture,
                    mip_level: 0,
                    origin: wgpu::Origin3d::ZERO,
                    aspect: wgpu::TextureAspect::All,
                },
                bytes,
                wgpu::TexelCopyBufferLayout {
                    offset: 0,
                    bytes_per_row: Some(use_w * 4),
                    rows_per_image: Some(use_h),
                },
                wgpu::Extent3d { width: use_w, height: use_h, depth_or_array_layers: 1 },
            );
            let view = texture.create_view(&wgpu::TextureViewDescriptor::default());
            let bind_group = self.device.create_bind_group(&wgpu::BindGroupDescriptor {
                label: Some("gs_cached_tex_bg"),
                layout: &self.tex_bgl,
                entries: &[
                    wgpu::BindGroupEntry { binding: 0, resource: wgpu::BindingResource::TextureView(&view) },
                    wgpu::BindGroupEntry { binding: 1, resource: wgpu::BindingResource::Sampler(&self.sampler) },
                ],
            });
            self.tex_cache.insert(key, CachedTex { _texture: texture, bind_group });
        }
        key
    }

    fn render_soft(&mut self) {
        let soft = self.soft.as_mut().unwrap();
        let (mut w, mut h) = (0i32, 0i32);
        (soft.fb_cb)(soft.buf.as_mut_ptr(), &mut w, &mut h);
        let w = (w.max(1) as u32).min(SOFT_W);
        let h = (h.max(1) as u32).min(SOFT_H);
        if std::env::var("MOH_RENDER_DEBUG").is_ok() {
            static FRAMES: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
            let n = FRAMES.fetch_add(1, Ordering::Relaxed);
            if n % 120 == 0 {
                let lit = soft.buf.iter().filter(|&&p| p & 0x00FF_FFFF != 0).count();
                eprintln!("[RENDER] soft frame {} {}x{} lit_pixels={}", n, w, h, lit);
            }
        }
        let bytes = unsafe { std::slice::from_raw_parts(soft.buf.as_ptr() as *const u8, (SOFT_W * SOFT_H * 4) as usize) };
        self.queue.write_texture(
            wgpu::TexelCopyTextureInfo {
                texture: &soft.tex,
                mip_level: 0,
                origin: wgpu::Origin3d::ZERO,
                aspect: wgpu::TextureAspect::All,
            },
            bytes,
            wgpu::TexelCopyBufferLayout { offset: 0, bytes_per_row: Some(w * 4), rows_per_image: Some(h) },
            wgpu::Extent3d { width: w, height: h, depth_or_array_layers: 1 },
        );
        let frame = match self.surface.get_current_texture() {
            Ok(f) => f,
            Err(_) => {
                self.surface.configure(&self.device, &self.config);
                return;
            }
        };
        let view = frame.texture.create_view(&wgpu::TextureViewDescriptor::default());
        let mut enc = self.device.create_command_encoder(&wgpu::CommandEncoderDescriptor::default());
        {
            let mut rp = enc.begin_render_pass(&wgpu::RenderPassDescriptor {
                label: Some("soft_pass"),
                color_attachments: &[Some(wgpu::RenderPassColorAttachment {
                    view: &view,
                    resolve_target: None,
                    ops: wgpu::Operations { load: wgpu::LoadOp::Clear(wgpu::Color::BLACK), store: wgpu::StoreOp::Store },
                })],
                depth_stencil_attachment: None,
                timestamp_writes: None,
                occlusion_query_set: None,
            });
            // 4:3 picture, letterboxed / pillarboxed to the window.
            let ww = self.config.width.max(1) as f32;
            let wh = self.config.height.max(1) as f32;
            let (vw, vh) = if ww / wh > 4.0 / 3.0 { (wh * 4.0 / 3.0, wh) } else { (ww, ww * 3.0 / 4.0) };
            rp.set_viewport((ww - vw) * 0.5, (wh - vh) * 0.5, vw, vh, 0.0, 1.0);
            rp.set_pipeline(&soft.pipe);
            rp.set_bind_group(0, &soft.bg, &[]);
            rp.draw(0..3, 0..1);
        }
        self.queue.submit(std::iter::once(enc.finish()));
        frame.present();
    }

    fn render(&mut self) {
        if self.soft.is_some() {
            self.render_soft();
            return;
        }
        let mut vtx_ptr: *const GsGpuVertex = std::ptr::null();
        let mut vtx_cnt: u32 = 0;
        let mut cmd_ptr: *const GsGpuCmd = std::ptr::null();
        let mut cmd_cnt: u32 = 0;

        unsafe {
            gs_gpu_acquire_frame(&mut vtx_ptr, &mut vtx_cnt, &mut cmd_ptr, &mut cmd_cnt);
        }

        let cmds_slice: Vec<GsGpuCmd> = if !cmd_ptr.is_null() && cmd_cnt > 0 {
            let n = (cmd_cnt as usize).min(MAX_DRAW_CMDS);
            unsafe { std::slice::from_raw_parts(cmd_ptr, n).to_vec() }
        } else {
            Vec::new()
        };

        if !vtx_ptr.is_null() && vtx_cnt > 0 {
            let n = (vtx_cnt as usize).min(MAX_VERTICES);
            let bytes = unsafe {
                std::slice::from_raw_parts(
                    vtx_ptr as *const u8,
                    n * std::mem::size_of::<GsGpuVertex>(),
                )
            };
            self.queue.write_buffer(&self.vtx_buf, 0, bytes);
        }

        // Pre-upload textures while VRAM is consistent, then release lock
        let mut tex_keys: Vec<Option<TexKey>> = Vec::with_capacity(cmds_slice.len());
        for cmd in &cmds_slice {
            if (cmd.flags & 1) != 0 {
                tex_keys.push(Some(self.get_or_upload_tex(cmd)));
            } else {
                tex_keys.push(None);
            }
        }

        unsafe {
            gs_gpu_release_frame();
        }

        let win_w = self.config.width.max(1) as f32;
        let win_h = self.config.height.max(1) as f32;
        let aspect_scale = ((4.0 / 3.0) / (win_w / win_h)).min(1.0);

        for (i, cmd) in cmds_slice.iter().enumerate() {
            let u = DrawUniform {
                aspect_scale,
                flags: cmd.flags,
                tcc: cmd.tcc,
                tfx: cmd.tfx,
                test_lo: cmd.test_lo,
                alpha_fix: cmd.alpha_fix,
                alpha_c_sel: (cmd.alpha_lo >> 4) & 3,
                _pad: 0,
            };
            let u_bytes = unsafe {
                std::slice::from_raw_parts(
                    &u as *const DrawUniform as *const u8,
                    std::mem::size_of::<DrawUniform>(),
                )
            };
            let off = i * UNIFORM_STRIDE;
            self.uniform_staging[off..off + u_bytes.len()].copy_from_slice(u_bytes);
        }
        if !cmds_slice.is_empty() {
            self.queue.write_buffer(
                &self.uniform_buf,
                0,
                &self.uniform_staging[..cmds_slice.len() * UNIFORM_STRIDE],
            );
        }

        let frame = match self.surface.get_current_texture() {
            Ok(f) => f,
            Err(_) => {
                self.surface.configure(&self.device, &self.config);
                return;
            }
        };
        let view = frame.texture.create_view(&wgpu::TextureViewDescriptor::default());
        let mut enc = self.device.create_command_encoder(&wgpu::CommandEncoderDescriptor::default());
        {
            let mut rp = enc.begin_render_pass(&wgpu::RenderPassDescriptor {
                label: Some("gs_hd_pass"),
                color_attachments: &[Some(wgpu::RenderPassColorAttachment {
                    view: &view,
                    resolve_target: None,
                    ops: wgpu::Operations {
                        load: wgpu::LoadOp::Clear(wgpu::Color::BLACK),
                        store: wgpu::StoreOp::Store,
                    },
                })],
                depth_stencil_attachment: None,
                timestamp_writes: None,
                occlusion_query_set: None,
            });
            self.record_draw_commands(
                &mut rp,
                &cmds_slice,
                &tex_keys,
                self.config.width.max(1),
                self.config.height.max(1),
                aspect_scale,
            );
        }
        self.queue.submit(std::iter::once(enc.finish()));
        frame.present();

        if !self.capture_done {
            if let Some(path) = self.capture_path.clone() {
                let target_frames: u32 = std::env::var("MOH_GPU_CAPTURE_AFTER")
                    .ok()
                    .and_then(|s| s.parse().ok())
                    .unwrap_or(20);
                if vtx_cnt >= 300 {
                    self.capture_nonempty_frames += 1;
                    if self.capture_nonempty_frames >= target_frames {
                        self.save_gpu_capture(&path, &cmds_slice, &tex_keys, aspect_scale);
                        self.capture_done = true;
                        if std::env::var("MOH_GPU_CAPTURE_EXIT").ok().as_deref() == Some("1") {
                            std::process::exit(0);
                        }
                    }
                }
            }
        }
    }
}

struct MohApp {
    gpu: Option<GpuState>,
    _fb_cb: FrameCallback,
    input: *mut MohFpsInput,
    keys_wasd: [bool; 4],
    keys_look: [bool; 4],
    mouse_captured: bool,
    /// F1 or middle click gave the cursor back during gameplay: no automatic capture until the
    /// next pause or menu.
    cursor_freed: bool,
    focused: bool,
    fullscreen: bool,
    cursor_norm: (f32, f32),
    win_size: (f32, f32),
    wheel_pulse_frames: u8,
    wheel_bit: u16,
    left_click_bits: u16,
}

// DualShock 2 button bits as used by MohFpsInput.pad_buttons (active-high here; the HLE pad
// code inverts them): SELECT L3 R3 START UP RIGHT DOWN LEFT L2 R2 L1 R1 TRI CIRCLE CROSS SQUARE.
const PAD_SELECT: u16 = 1 << 0;
const PAD_L3: u16 = 1 << 1;
const PAD_R3: u16 = 1 << 2;
const PAD_START: u16 = 1 << 3;
const PAD_UP: u16 = 1 << 4;
const PAD_RIGHT: u16 = 1 << 5;
const PAD_DOWN: u16 = 1 << 6;
const PAD_LEFT: u16 = 1 << 7;
const PAD_L2: u16 = 1 << 8;
const PAD_R2: u16 = 1 << 9;
const PAD_L1: u16 = 1 << 10;
const PAD_R1: u16 = 1 << 11;
const PAD_TRIANGLE: u16 = 1 << 12;
const PAD_CIRCLE: u16 = 1 << 13;
const PAD_CROSS: u16 = 1 << 14;
const PAD_SQUARE: u16 = 1 << 15;

/// Keyboard -> pad button, for the game's default controller layout: L1 aim, R1 fire, L2/L3
/// sprint, R2 grenade, R3 melee, CROSS reload/use, SQUARE crouch, TRIANGLE jump, CIRCLE change
/// weapon, START pause. In menus CROSS is OK and TRIANGLE is Back.
/// WASD always drive the left stick; with the cursor free (menus) they also press the D-pad.
fn key_bit(code: KeyCode, captured: bool) -> u16 {
    if captured {
        match code {
            KeyCode::Space => return PAD_TRIANGLE,
            KeyCode::Escape => return PAD_START,
            KeyCode::KeyR | KeyCode::KeyE | KeyCode::KeyF => return PAD_CROSS,
            KeyCode::KeyC | KeyCode::ControlLeft => return PAD_SQUARE,
            KeyCode::KeyQ => return PAD_CIRCLE,
            _ => {}
        }
    }
    match code {
        KeyCode::Enter | KeyCode::NumpadEnter | KeyCode::KeyP => PAD_START,
        KeyCode::Tab => PAD_SELECT,
        KeyCode::Space => PAD_CROSS,
        KeyCode::Escape | KeyCode::Backspace => PAD_TRIANGLE,
        KeyCode::KeyC => PAD_CIRCLE,
        KeyCode::KeyR => PAD_SQUARE,
        KeyCode::KeyG => PAD_R2,
        KeyCode::ShiftLeft => PAD_L3,
        KeyCode::KeyV => PAD_R3,
        KeyCode::Digit1 => PAD_UP,
        KeyCode::Digit2 => PAD_RIGHT,
        KeyCode::Digit3 => PAD_DOWN,
        KeyCode::Digit4 => PAD_LEFT,
        // Captured (FPS) mode: arrows are keyboard look on the right stick instead.
        KeyCode::ArrowUp if !captured => PAD_UP,
        KeyCode::ArrowRight if !captured => PAD_RIGHT,
        KeyCode::ArrowDown if !captured => PAD_DOWN,
        KeyCode::ArrowLeft if !captured => PAD_LEFT,
        KeyCode::KeyW if !captured => PAD_UP,
        KeyCode::KeyD if !captured => PAD_RIGHT,
        KeyCode::KeyS if !captured => PAD_DOWN,
        KeyCode::KeyA if !captured => PAD_LEFT,
        _ => 0,
    }
}

impl MohApp {
    /// Drop every held input (focus loss, capture toggle) so no key stays stuck down.
    fn release_all(&mut self) {
        self.keys_wasd = [false; 4];
        self.keys_look = [false; 4];
        self.wheel_bit = 0;
        self.wheel_pulse_frames = 0;
        self.left_click_bits = 0;
        if !self.input.is_null() {
            unsafe {
                (*self.input).pad_buttons = 0;
                (*self.input).lx = 0.0;
                (*self.input).ly = 0.0;
                (*self.input).rx = 0.0;
                (*self.input).ry = 0.0;
                (*self.input).mouse_dx = 0.0;
                (*self.input).mouse_dy = 0.0;
            }
        }
    }

    /// Short button pulse (mouse wheel): held for a few presenter frames, then released.
    fn pulse(&mut self, bit: u16) {
        if self.input.is_null() { return; }
        unsafe {
            if self.wheel_bit != 0 { (*self.input).pad_buttons &= !self.wheel_bit; }
            (*self.input).pad_buttons |= bit;
        }
        self.wheel_bit = bit;
        self.wheel_pulse_frames = 6;
    }

    fn set_fps_capture(&mut self, enable: bool) {
        if let Some(gpu) = &self.gpu {
            if enable {
                if gpu.window.set_cursor_grab(CursorGrabMode::Locked).is_err() {
                    let _ = gpu.window.set_cursor_grab(CursorGrabMode::Confined);
                }
                gpu.window.set_cursor_visible(false);
                gpu.window.set_title("Medal of Honor: Vanguard | Esc: Pause | F1: Free the mouse | F11: Fullscreen");
            } else {
                let _ = gpu.window.set_cursor_grab(CursorGrabMode::None);
                gpu.window.set_cursor_visible(true);
                gpu.window.set_title("Medal of Honor: Vanguard | Enter: OK | Esc: Back | F11: Fullscreen");
            }
            self.mouse_captured = enable;
        }
        // WASD switch between D-pad and stick-only with the mode: start clean.
        self.release_all();
    }

    /// F1 / middle click.
    fn toggle_capture(&mut self) {
        self.cursor_freed = self.mouse_captured;
        self.set_fps_capture(!self.mouse_captured);
    }

    /// Follow the game: grab the mouse in gameplay, give it back in menus and pause.
    fn update_capture(&mut self) {
        let playing = unsafe { moh_input_in_gameplay() } != 0;
        if !playing {
            self.cursor_freed = false;
            if self.mouse_captured { self.set_fps_capture(false); }
        } else if self.focused && !self.mouse_captured && !self.cursor_freed {
            self.set_fps_capture(true);
        }
    }

    fn toggle_fullscreen(&mut self) {
        if let Some(gpu) = &self.gpu {
            self.fullscreen = !self.fullscreen;
            if self.fullscreen {
                gpu.window.set_fullscreen(Some(Fullscreen::Borderless(None)));
            } else {
                gpu.window.set_fullscreen(None);
            }
        }
    }
}

impl ApplicationHandler for MohApp {
    fn resumed(&mut self, event_loop: &ActiveEventLoop) {
        if self.gpu.is_none() {
            let attrs = Window::default_attributes()
                .with_title("Medal of Honor: Vanguard | Enter: OK | Esc: Back | F11: Fullscreen")
                .with_inner_size(PhysicalSize::new(1600u32, 900u32));
            let win = Arc::new(event_loop.create_window(attrs).expect("create_window"));
            let sz = win.inner_size();
            self.win_size = (sz.width.max(1) as f32, sz.height.max(1) as f32);
            self.gpu = Some(GpuState::new(win, self._fb_cb, soft_mode()));
        }
    }

    fn device_event(&mut self, _el: &ActiveEventLoop, _id: DeviceId, event: DeviceEvent) {
        if let DeviceEvent::MouseMotion { delta: (dx, dy) } = event {
            if self.mouse_captured && !self.input.is_null() {
                unsafe {
                    (*self.input).mouse_dx += dx as f32;
                    (*self.input).mouse_dy += dy as f32;
                }
            }
        }
    }

    fn window_event(&mut self, event_loop: &ActiveEventLoop, _id: WindowId, event: WindowEvent) {
        match event {
            WindowEvent::CloseRequested => {
                RUNNING.store(false, Ordering::SeqCst);
                event_loop.exit();
            }
            WindowEvent::Resized(sz) => {
                self.win_size = (sz.width.max(1) as f32, sz.height.max(1) as f32);
                if let Some(gpu) = &mut self.gpu {
                    gpu.resize(sz.width, sz.height);
                }
            }
            WindowEvent::CursorMoved { position, .. } => {
                self.cursor_norm = (
                    (position.x as f32 / self.win_size.0).clamp(0.0, 1.0),
                    (position.y as f32 / self.win_size.1).clamp(0.0, 1.0),
                );
            }
            WindowEvent::Focused(true) => { self.focused = true; }
            WindowEvent::Focused(false) => {
                self.focused = false;
                // Alt-Tab etc.: key-up events go to the other window, so drop everything.
                if self.mouse_captured { self.set_fps_capture(false); } else { self.release_all(); }
            }
            WindowEvent::MouseWheel { delta, .. } => {
                if !self.input.is_null() {
                    let dy = match delta {
                        MouseScrollDelta::LineDelta(_, y) => y,
                        MouseScrollDelta::PixelDelta(p) => p.y as f32,
                    };
                    if dy.abs() > 0.01 {
                        // Menu mode: D-pad up/down. FPS mode: CIRCLE (change weapon).
                        let bit = if self.mouse_captured { PAD_CIRCLE }
                                  else if dy > 0.0 { PAD_UP } else { PAD_DOWN };
                        self.pulse(bit);
                    }
                }
            }
            WindowEvent::MouseInput { state, button, .. } => {
                let pressed = state == ElementState::Pressed;
                if button == MouseButton::Middle && pressed {
                    self.toggle_capture();
                    return;
                }
                if !self.input.is_null() {
                    if self.mouse_captured {
                        let bit: u16 = match button {
                            MouseButton::Left => PAD_R1,    // fire
                            MouseButton::Right => PAD_L1,   // aim down sights
                            MouseButton::Back => PAD_R3,    // melee
                            MouseButton::Forward => PAD_R2, // grenade
                            _ => 0,
                        };
                        unsafe {
                            if pressed { (*self.input).pad_buttons |= bit; }
                            else { (*self.input).pad_buttons &= !bit; }
                        }
                    } else {
                        match button {
                            MouseButton::Left => {
                                if pressed {
                                    let (cx, cy) = self.cursor_norm;
                                    // Aspect-correct 16:9 hit-box for "Yes" button on right half of dialogue
                                    let bits = if cx >= 0.52 && cx <= 0.72 && cy >= 0.54 && cy <= 0.72 {
                                        PAD_CIRCLE
                                    } else {
                                        PAD_CROSS
                                    };
                                    self.left_click_bits = bits;
                                    unsafe { (*self.input).pad_buttons |= bits; }
                                } else {
                                    unsafe { (*self.input).pad_buttons &= !self.left_click_bits; }
                                    self.left_click_bits = 0;
                                }
                            }
                            MouseButton::Right => {
                                let bit = PAD_TRIANGLE; // Back
                                unsafe {
                                    if pressed { (*self.input).pad_buttons |= bit; }
                                    else { (*self.input).pad_buttons &= !bit; }
                                }
                            }
                            _ => {}
                        }
                    }
                }
            }
            WindowEvent::KeyboardInput { event, .. } => {
                let pressed = event.state == ElementState::Pressed;
                if let PhysicalKey::Code(code) = event.physical_key {
                    if code == KeyCode::F1 && pressed {
                        self.toggle_capture();
                        return;
                    }
                    if code == KeyCode::F11 && pressed {
                        self.toggle_fullscreen();
                        return;
                    }
                    match code {
                        KeyCode::KeyW => self.keys_wasd[0] = pressed,
                        KeyCode::KeyS => self.keys_wasd[1] = pressed,
                        KeyCode::KeyA => self.keys_wasd[2] = pressed,
                        KeyCode::KeyD => self.keys_wasd[3] = pressed,
                        KeyCode::ArrowUp => self.keys_look[0] = pressed && self.mouse_captured,
                        KeyCode::ArrowDown => self.keys_look[1] = pressed && self.mouse_captured,
                        KeyCode::ArrowLeft => self.keys_look[2] = pressed && self.mouse_captured,
                        KeyCode::ArrowRight => self.keys_look[3] = pressed && self.mouse_captured,
                        _ => {}
                    }
                    if event.repeat { return; }
                    if !self.input.is_null() {
                        let bit = key_bit(code, self.mouse_captured);
                        unsafe {
                            if pressed { (*self.input).pad_buttons |= bit; }
                            else { (*self.input).pad_buttons &= !bit; }
                            (*self.input).ly = (if self.keys_wasd[1] { 1.0 } else { 0.0 })
                                - (if self.keys_wasd[0] { 1.0 } else { 0.0 });
                            (*self.input).lx = (if self.keys_wasd[3] { 1.0 } else { 0.0 })
                                - (if self.keys_wasd[2] { 1.0 } else { 0.0 });
                            // Keyboard look (captured mode); mouse motion adds on top in the HLE.
                            (*self.input).ry = (if self.keys_look[1] { 1.0 } else { 0.0 })
                                - (if self.keys_look[0] { 1.0 } else { 0.0 });
                            (*self.input).rx = (if self.keys_look[3] { 1.0 } else { 0.0 })
                                - (if self.keys_look[2] { 1.0 } else { 0.0 });
                        }
                    }
                }
            }
            WindowEvent::RedrawRequested => {
                // Cap the presenter at ~60 Hz: some drivers ignore FIFO when the swapchain is
                // not composited, and an uncapped loop steals a core from the game thread.
                {
                    static LAST: std::sync::Mutex<Option<std::time::Instant>> = std::sync::Mutex::new(None);
                    let frame = std::time::Duration::from_micros(16_667);
                    let mut last = LAST.lock().unwrap();
                    if let Some(t) = *last {
                        let el = t.elapsed();
                        if el < frame { std::thread::sleep(frame - el); }
                    }
                    *last = Some(std::time::Instant::now());
                }
                if self.wheel_pulse_frames > 0 {
                    self.wheel_pulse_frames -= 1;
                    if self.wheel_pulse_frames == 0 && !self.input.is_null() && self.wheel_bit != 0 {
                        unsafe { (*self.input).pad_buttons &= !self.wheel_bit; }
                        self.wheel_bit = 0;
                    }
                }
                self.update_capture();
                if let Some(gpu) = &mut self.gpu {
                    gpu.render();
                    gpu.window.request_redraw();
                }
            }
            _ => {}
        }
    }
}

fn soft_mode() -> bool {
    std::env::var("MOH_RENDERER").map(|v| v != "gpu").unwrap_or(true)
}

#[no_mangle]
pub extern "C" fn moh_render_run_window(fb_cb: FrameCallback, input: *mut MohFpsInput) {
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
    // MOH_RENDERER=gpu selects the experimental GPU draw-list path; default is the software
    // GS framebuffer, which renders every target and effect the rasterizer supports.
    unsafe { gs_set_gpu_mode(if soft_mode() { 0 } else { 1 }); }
    RUNNING.store(true, Ordering::SeqCst);
    let event_loop = EventLoop::new().expect("winit EventLoop");
    event_loop.set_control_flow(ControlFlow::Poll);
    let mut app = MohApp {
        gpu: None,
        _fb_cb: fb_cb,
        input,
        keys_wasd: [false; 4],
        keys_look: [false; 4],
        mouse_captured: false,
        cursor_freed: false,
        focused: true,
        fullscreen: false,
        cursor_norm: (0.5, 0.5),
        win_size: (1600.0, 900.0),
        wheel_pulse_frames: 0,
        wheel_bit: 0,
        left_click_bits: 0,
    };
    let _ = event_loop.run_app(&mut app);
    RUNNING.store(false, Ordering::SeqCst);
    unsafe { gs_set_gpu_mode(0); }
}

#[no_mangle]
pub extern "C" fn moh_render_is_running() -> i32 {
    if RUNNING.load(Ordering::SeqCst) { 1 } else { 0 }
}
