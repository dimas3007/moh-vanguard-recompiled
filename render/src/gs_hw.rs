//! Hardware renderer for the PS2 Graphics Synthesizer.
//!
//! gs/gs_hw_front.h turns GS primitives into batches (`GsHwDraw`); this file maps them to GPU
//! surfaces and textures. The GS thread (`Hw`) only builds a list of operations per displayed
//! frame; the "gs-gpu" thread (`Exec`) encodes and submits it.
//!
//! * A colour surface stands for a GS buffer with a base page and a width. Surfaces of at least 512
//!   pixels width are drawn at output resolution, smaller ones (bloom, probes) at 1x and they read
//!   big surfaces through a box-filtered 1x copy.
//! * GS memory is tracked in 256-byte blocks: per 8 KB page one surface may own the newest contents,
//!   with a bit per block. A block the CPU writes goes back to GS memory; a surface loads missing
//!   blocks from GS memory (or from another surface) before it is drawn to or sampled.
//! * Textures in GS memory are decoded to RGBA8 with their palette, keyed by content.
use crate::gpu::{self, Gpu};
use std::cell::RefCell;
use std::collections::HashMap;
use std::rc::Rc;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering::*};
use std::sync::mpsc::{sync_channel, Receiver, Sender, SyncSender};
use std::sync::{Arc, Mutex};
use std::time::Instant;

/// Fast hasher for the small integer keys looked up on every draw.
#[derive(Default)]
struct KeyHash(u64);
impl std::hash::Hasher for KeyHash {
    fn finish(&self) -> u64 { self.0 ^ self.0 >> 29 }
    fn write(&mut self, b: &[u8]) { for &c in b { self.write_u64(c as u64); } }
    fn write_u8(&mut self, v: u8) { self.write_u64(v as u64); }
    fn write_u32(&mut self, v: u32) { self.write_u64(v as u64); }
    fn write_i32(&mut self, v: i32) { self.write_u64(v as u32 as u64); }
    fn write_u64(&mut self, v: u64) { self.0 = (self.0.rotate_left(23) ^ v).wrapping_mul(0x9E37_79B9_7F4A_7C15); }
    fn write_usize(&mut self, v: usize) { self.write_u64(v as u64); }
}
type Map<K, V> = HashMap<K, V, std::hash::BuildHasherDefault<KeyHash>>;

#[repr(C)]
#[derive(Copy, Clone)]
pub struct GsHwVtx { x: f32, y: f32, z: f32, rgba: u32, s: f32, t: f32, q: f32, fog: u32 }

#[repr(C)]
#[derive(Copy, Clone, Default)]
pub struct GsHwSpr { r: [f32; 4], uv: [f32; 4], z: f32, rgba: u32, fog: u32, pad: u32 }

/// Same layout as GsHwDraw in gs/gs_hw.h.
#[repr(C)]
pub struct GsHwDraw {
    flags: u32,
    fbp: u32, fbw: u32, fpsm: u32, fbmsk: u32,
    zbp: u32, zpsm: u32, ztst: u32,
    test: u32,
    alpha: u32, fix: u32,
    fogcol: u32, texa: u32,
    tbp: u32, tbw: u32, tpsm: u32, tcc: u32, tfx: u32,
    tw: i32, th: i32,
    wms: u32, wmt: u32,
    minu: i32, maxu: i32, minv: i32, maxv: i32,
    sc: [i32; 4],
    palver: u32, pal_n: u32,
    pal_hash: u64,
    pal: *const u32,
    bb: [i32; 4],
    uvb: [f32; 4],
    amin: u32, amax: u32,
    v: *const GsHwVtx, idx: *const u32, spr: *const GsHwSpr,
    nv: u32, ni: u32, nspr: u32, pad: u32,
}

const TEX: u32 = 1; const ABE: u32 = 2; const FGE: u32 = 4; const FBA: u32 = 8; const PABE: u32 = 16;
const COLCLAMP: u32 = 32; const BILINEAR: u32 = 64; const PERSP: u32 = 128; const ZWRITE: u32 = 512;
const SPRITE: u32 = 1024;

extern "C" {
    fn gs_hw_read_rect(bp: u32, bw: u32, psm: u32, x: i32, y: i32, w: i32, h: i32, raw: *mut u32);
    fn gs_hw_write_rect(bp: u32, bw: u32, psm: u32, x: i32, y: i32, w: i32, h: i32, raw: *const u32);
    fn gs_hw_decode(bp: u32, bw: u32, psm: u32, x: i32, y: i32, w: i32, h: i32, pal: *const u32, texa: u32, out: *mut u32);
    fn gs_hw_blocks(bp: u32, bw: u32, psm: u32, x: i32, y: i32, w: i32, h: i32, out: *mut u16, cap: u32) -> u32;
    fn gs_hw_hash_blocks(blk: *const u16, n: u32, seed: u64) -> u64;
    fn gs_hw_addr(bp: u32, bw: u32, psm: u32, x: u32, y: u32) -> u32;
}

// ---------------------------------------------------------------- settings and shared state

/// Picture size in the window (present.rs), used by scale = window.
pub static WANT_W: AtomicU32 = AtomicU32::new(0);
pub static WANT_H: AtomicU32 = AtomicU32::new(0);
/// Milliseconds * 1000 of the last frame: encoder thread CPU, GPU.
static ENC_US: AtomicU64 = AtomicU64::new(0);
static GPU_US: AtomicU64 = AtomicU64::new(0);
static FRAMES: AtomicU64 = AtomicU64::new(0);

/// The newest displayed frame.
#[derive(Clone)]
pub struct Shown { pub tex: wgpu::Texture, pub view: wgpu::TextureView }
pub static SHOWN: Mutex<Option<Shown>> = Mutex::new(None);

#[repr(C)]
#[derive(Copy, Clone, Default)]
struct U {
    inv: [f32; 2], scale: [f32; 2],
    tdim: [f32; 2], tscale: [f32; 2],
    torg: [f32; 2], shift: [f32; 2],
    size: [i32; 2], wrap: [u32; 2],
    region: [i32; 4],
    flags: u32, atst: u32, aref: f32, src: u32,
    fog: [f32; 4],
    ablend: [u32; 4],
    fix: f32, bout: u32, fbmsk: u32, datm: u32,
    ta: [f32; 4],
    page: [i32; 4],
    org: [f32; 4],
}
const U_STRIDE: usize = 256;

const F_TEX: u32 = 1; const F_FGE: u32 = 2; const F_FBA: u32 = 4; const F_LINEAR: u32 = 8;
const F_SPRITE: u32 = 16; const F_TCC: u32 = 32; const F_HWSAMPLE: u32 = 64; const F_CT24: u32 = 128;
const F_ATEST: u32 = 256; const F_ATFAIL: u32 = 512; const F_DATE: u32 = 1024; const F_DSTRGB24: u32 = 2048;
const F_COLCLAMP: u32 = 4096; const F_PABE: u32 = 8192; const F_ABE: u32 = 16384; const F_MASK: u32 = 32768;
const F_LOD0: u32 = 1 << 18; const F_BLOCKY: u32 = 1 << 19;
const F_COPY: u32 = 1 << 20; const F_FREE: u32 = 1 << 21;

const SMP_REPX: u32 = 1; const SMP_REPY: u32 = 2; const SMP_MIPS: u32 = 4;

// ---------------------------------------------------------------- operations of one frame

enum Op {
    Pass { color: wgpu::TextureView, resolve: Option<wgpu::TextureView>, depth: Option<wgpu::TextureView>, clear: bool, clear_depth: bool },
    End,
    Pipe(wgpu::RenderPipeline),
    Bind(u32, wgpu::BindGroup),
    Uni(u32),
    Scissor([u32; 4]),
    Tri { first: u32, count: u32, base: i32 },
    Spr { first: u32, count: u32 },
    Copy { src: wgpu::Texture, dst: wgpu::Texture, r: [u32; 4] },
    Read { src: wgpu::Texture, r: [u32; 4], done: Sender<Vec<u32>> },
    Shown(Shown),
    Sync(Sender<()>),
}

struct Upload { tex: wgpu::Texture, levels: Vec<(u32, u32, Vec<u32>)> }

#[derive(Default)]
struct Frame { vtx: Vec<u8>, idx: Vec<u32>, spr: Vec<GsHwSpr>, uni: Vec<u8>, ops: Vec<Op>, uploads: Vec<Upload>, quit: bool }

fn bytes_of<T: Copy>(s: &[T]) -> &[u8] {
    unsafe { std::slice::from_raw_parts(s.as_ptr() as *const u8, std::mem::size_of_val(s)) }
}

// ---------------------------------------------------------------- GPU objects

struct Img {
    tex: wgpu::Texture,
    view: wgpu::TextureView,
    w: u32, h: u32,
    bgs: RefCell<Vec<(u32, wgpu::BindGroup)>>,
}

const RGBA8: wgpu::TextureFormat = wgpu::TextureFormat::Rgba8Unorm;
const Z32: wgpu::TextureFormat = wgpu::TextureFormat::Depth32Float;

struct Surf {
    fbp: u32, fbw: u32, c16: u32, // c16: 0, or the 16-bit PSM
    gw: u32, gh: u32,             // GS pixels
    sx: f32, sy: f32,
    img: Rc<Img>,                 // single sample
    ms: Option<(wgpu::Texture, wgpu::TextureView)>,
    ms_dirty: bool,
    native: Option<Rc<Img>>,
    native_ver: u64,
    ver: u64,
    used_depth: bool,
    held: ([i32; 4], u64),        // a rectangle whose newest contents are here, as of Hw::own_ver
}

struct Depth { zbp: u32, w: u32, h: u32, samples: u32, view: wgpu::TextureView, fresh: bool }

#[derive(Hash, PartialEq, Eq, Clone, Copy, Debug)]
struct PipeKey { bout: u8, blend: u8, mask: u8, zcmp: u8, zwrite: bool, depth: bool, samples: u8, spr: bool, test: u8 } // test: 0 none, 1 discard, 2 sample coverage

struct Tables {
    ubl: wgpu::BindGroupLayout, tbl: wgpu::BindGroupLayout, abl: wgpu::BindGroupLayout,
    layout: wgpu::PipelineLayout,
    module: wgpu::ShaderModule,
}

fn vertex_layouts() -> (Vec<wgpu::VertexAttribute>, Vec<wgpu::VertexAttribute>) {
    use wgpu::VertexFormat::*;
    let a = |f, o, l| wgpu::VertexAttribute { format: f, offset: o, shader_location: l };
    (vec![a(Float32x3, 0, 0), a(Unorm8x4, 12, 1), a(Float32x3, 16, 2), a(Uint32, 28, 3)],
     vec![a(Float32x4, 0, 0), a(Float32x4, 16, 1), a(Float32, 32, 2), a(Unorm8x4, 36, 3), a(Uint32, 40, 4)])
}

impl Tables {
    fn new(g: &Gpu) -> Self {
        let d = &g.device;
        let t = |b, st| wgpu::BindGroupLayoutEntry {
            binding: b, visibility: wgpu::ShaderStages::FRAGMENT,
            ty: wgpu::BindingType::Texture { sample_type: st, view_dimension: wgpu::TextureViewDimension::D2, multisampled: false },
            count: None,
        };
        let fl = wgpu::TextureSampleType::Float { filterable: true };
        let ubl = d.create_bind_group_layout(&wgpu::BindGroupLayoutDescriptor { label: None, entries: &[wgpu::BindGroupLayoutEntry {
            binding: 0, visibility: wgpu::ShaderStages::VERTEX_FRAGMENT,
            ty: wgpu::BindingType::Buffer { ty: wgpu::BufferBindingType::Uniform, has_dynamic_offset: true, min_binding_size: None },
            count: None,
        }] });
        let tbl = d.create_bind_group_layout(&wgpu::BindGroupLayoutDescriptor { label: None, entries: &[t(0, fl), wgpu::BindGroupLayoutEntry {
            binding: 1, visibility: wgpu::ShaderStages::FRAGMENT,
            ty: wgpu::BindingType::Sampler(wgpu::SamplerBindingType::Filtering), count: None,
        }] });
        let abl = d.create_bind_group_layout(&wgpu::BindGroupLayoutDescriptor { label: None, entries: &[t(0, fl), t(1, fl), t(2, wgpu::TextureSampleType::Uint)] });
        let layout = d.create_pipeline_layout(&wgpu::PipelineLayoutDescriptor { label: None, bind_group_layouts: &[&ubl, &tbl, &abl], push_constant_ranges: &[] });
        let module = d.create_shader_module(wgpu::ShaderModuleDescriptor { label: Some("gs_hw"), source: wgpu::ShaderSource::Wgsl(include_str!("gs_hw.wgsl").into()) });
        Tables { ubl, tbl, abl, layout, module }
    }

    fn pipeline(&self, d: &wgpu::Device, k: PipeKey) -> wgpu::RenderPipeline {
        use wgpu::{BlendFactor as F, BlendOperation as O};
        let c = |s, dd, o| wgpu::BlendComponent { src_factor: s, dst_factor: dd, operation: o };
        let col = match k.blend {
            0 => None,
            1 => Some(c(F::One, F::OneMinusSrc1, O::Add)),
            2 => Some(c(F::One, F::One, O::Add)),
            3 => Some(c(F::One, F::One, O::ReverseSubtract)),
            4 => Some(c(F::Dst, F::Src1, O::Add)),
            5 => Some(c(F::Dst, F::One, O::Add)),
            6 => Some(c(F::One, F::Src1, O::Add)),
            7 => Some(c(F::One, F::Src1, O::Subtract)),
            8 => Some(c(F::One, F::Src1, O::ReverseSubtract)),
            9 => Some(c(F::Zero, F::OneMinusSrc1, O::Add)),
            _ => Some(c(F::DstAlpha, F::One, O::Add)),
        };
        let blend = col.map(|color| wgpu::BlendState { color, alpha: wgpu::BlendComponent::REPLACE });
        let (va, sa) = vertex_layouts();
        let vb = if k.spr {
            wgpu::VertexBufferLayout { array_stride: 48, step_mode: wgpu::VertexStepMode::Instance, attributes: &sa }
        } else {
            wgpu::VertexBufferLayout { array_stride: 32, step_mode: wgpu::VertexStepMode::Vertex, attributes: &va }
        };
        d.create_render_pipeline(&wgpu::RenderPipelineDescriptor {
            label: None, layout: Some(&self.layout),
            vertex: wgpu::VertexState { module: &self.module, entry_point: Some(if k.spr { "vs_spr" } else { "vs_tri" }), compilation_options: Default::default(), buffers: &[vb] },
            primitive: Default::default(),
            depth_stencil: k.depth.then(|| wgpu::DepthStencilState {
                format: Z32, depth_write_enabled: k.zwrite,
                depth_compare: match k.zcmp { 0 => wgpu::CompareFunction::Never, 1 => wgpu::CompareFunction::Always, 2 => wgpu::CompareFunction::GreaterEqual, _ => wgpu::CompareFunction::Greater },
                stencil: Default::default(), bias: Default::default(),
            }),
            multisample: wgpu::MultisampleState { count: k.samples as u32, ..Default::default() },
            fragment: Some(wgpu::FragmentState {
                module: &self.module, entry_point: Some(match (k.test, matches!(k.blend, 1 | 4 | 6..=9)) { (0, false) => "fs_plain", (0, true) => "fs_plain2", (1, false) => "fs_test", (1, true) => "fs_test2", (_, false) => "fs_cover", (_, true) => "fs_cover2" }), compilation_options: Default::default(),
                targets: &[Some(wgpu::ColorTargetState { format: RGBA8, blend, write_mask: wgpu::ColorWrites::from_bits_truncate(k.mask as u32) })],
            }),
            multiview: None, cache: None,
        })
    }

    fn blit_pipeline(&self, d: &wgpu::Device, boxf: bool, samples: u32) -> wgpu::RenderPipeline {
        let (_, sa) = vertex_layouts();
        d.create_render_pipeline(&wgpu::RenderPipelineDescriptor {
            label: None, layout: Some(&self.layout),
            vertex: wgpu::VertexState { module: &self.module, entry_point: Some("vs_blit"), compilation_options: Default::default(),
                buffers: &[wgpu::VertexBufferLayout { array_stride: 48, step_mode: wgpu::VertexStepMode::Instance, attributes: &sa[..2] }] },
            primitive: Default::default(), depth_stencil: None,
            multisample: wgpu::MultisampleState { count: samples, ..Default::default() },
            fragment: Some(wgpu::FragmentState {
                module: &self.module, entry_point: Some(if boxf { "fs_box" } else { "fs_blit" }), compilation_options: Default::default(),
                targets: &[Some(wgpu::ColorTargetState { format: RGBA8, blend: None, write_mask: wgpu::ColorWrites::ALL })],
            }),
            multiview: None, cache: None,
        })
    }
}

fn make_tex(d: &wgpu::Device, w: u32, h: u32, mips: u32, samples: u32, format: wgpu::TextureFormat, usage: wgpu::TextureUsages) -> (wgpu::Texture, wgpu::TextureView) {
    let tex = d.create_texture(&wgpu::TextureDescriptor {
        label: None, size: wgpu::Extent3d { width: w.max(1), height: h.max(1), depth_or_array_layers: 1 },
        mip_level_count: mips, sample_count: samples, dimension: wgpu::TextureDimension::D2, format, usage, view_formats: &[],
    });
    let view = tex.create_view(&Default::default());
    (tex, view)
}

// ---------------------------------------------------------------- encoder thread

struct Exec {
    gpu: Arc<Gpu>,
    ubl: wgpu::BindGroupLayout,
    vb: wgpu::Buffer, ib: wgpu::Buffer, sb: wgpu::Buffer, ub: wgpu::Buffer,
    ubg: wgpu::BindGroup,
    subs: Vec<wgpu::SubmissionIndex>,
    qs: Option<(wgpu::QuerySet, wgpu::Buffer)>,
    qread: Vec<(wgpu::Buffer, Arc<AtomicBool>)>,
}

impl Exec {
    fn buf(d: &wgpu::Device, size: u64, usage: wgpu::BufferUsages) -> wgpu::Buffer {
        d.create_buffer(&wgpu::BufferDescriptor { label: None, size, usage: usage | wgpu::BufferUsages::COPY_DST, mapped_at_creation: false })
    }

    fn ubind(d: &wgpu::Device, l: &wgpu::BindGroupLayout, b: &wgpu::Buffer) -> wgpu::BindGroup {
        d.create_bind_group(&wgpu::BindGroupDescriptor { label: None, layout: l, entries: &[wgpu::BindGroupEntry {
            binding: 0,
            resource: wgpu::BindingResource::Buffer(wgpu::BufferBinding { buffer: b, offset: 0, size: wgpu::BufferSize::new(std::mem::size_of::<U>() as u64) }),
        }] })
    }

    fn new(gpu: Arc<Gpu>, ubl: wgpu::BindGroupLayout) -> Self {
        use wgpu::BufferUsages as B;
        let d = &gpu.device;
        let ub = Self::buf(d, 1 << 20, B::UNIFORM);
        let ubg = Self::ubind(d, &ubl, &ub);
        let qs = gpu.timestamps.then(|| (
            d.create_query_set(&wgpu::QuerySetDescriptor { label: None, ty: wgpu::QueryType::Timestamp, count: 2 }),
            d.create_buffer(&wgpu::BufferDescriptor { label: None, size: 16, usage: B::QUERY_RESOLVE | B::COPY_SRC, mapped_at_creation: false }),
        ));
        Exec {
            vb: Self::buf(d, 4 << 20, B::VERTEX), ib: Self::buf(d, 1 << 20, B::INDEX), sb: Self::buf(d, 1 << 20, B::VERTEX), ub, ubg, ubl,
            subs: Vec::new(), qs, qread: Vec::new(), gpu,
        }
    }

    fn run(mut self, rx: Receiver<Frame>) {
        while let Ok(f) = rx.recv() {
            if f.quit { break; }
            let t0 = Instant::now();
            let whole = f.ops.iter().any(|o| matches!(o, Op::Shown(_)));
            self.frame(f);
            if whole { ENC_US.store(t0.elapsed().as_micros() as u64, Relaxed); }
        }
    }

    fn frame(&mut self, f: Frame) {
        use wgpu::BufferUsages as B;
        let gpu = self.gpu.clone();
        let (d, q) = (&gpu.device, &gpu.queue);
        for u in &f.uploads {
            for (l, (w, h, px)) in u.levels.iter().enumerate() {
                q.write_texture(
                    wgpu::TexelCopyTextureInfo { texture: &u.tex, mip_level: l as u32, origin: wgpu::Origin3d::ZERO, aspect: wgpu::TextureAspect::All },
                    bytes_of(px),
                    wgpu::TexelCopyBufferLayout { offset: 0, bytes_per_row: Some(w * 4), rows_per_image: None },
                    wgpu::Extent3d { width: *w, height: *h, depth_or_array_layers: 1 },
                );
            }
        }
        let grow = |b: &mut wgpu::Buffer, need: usize, u: B| -> bool {
            if (b.size() as usize) < need { *b = Self::buf(d, (need as u64 * 3 / 2 + 255) & !255, u); true } else { false }
        };
        grow(&mut self.vb, f.vtx.len(), B::VERTEX);
        grow(&mut self.ib, f.idx.len() * 4, B::INDEX);
        grow(&mut self.sb, f.spr.len() * 48, B::VERTEX);
        if grow(&mut self.ub, f.uni.len(), B::UNIFORM) { self.ubg = Self::ubind(d, &self.ubl, &self.ub); }
        if !f.vtx.is_empty() { q.write_buffer(&self.vb, 0, &f.vtx); }
        if !f.idx.is_empty() { q.write_buffer(&self.ib, 0, bytes_of(&f.idx)); }
        if !f.spr.is_empty() { q.write_buffer(&self.sb, 0, bytes_of(&f.spr)); }
        if !f.uni.is_empty() { q.write_buffer(&self.ub, 0, &f.uni); }

        let mut enc = d.create_command_encoder(&Default::default());
        let npass = f.ops.iter().filter(|o| matches!(o, Op::Pass { .. })).count();
        let mut pi = 0;
        let mut vbuf = 0; // vertex buffer set in this pass: 1 triangles, 2 sprites
        let mut pass: Option<wgpu::RenderPass<'static>> = None;
        let mut shown = None;
        let mut reads = Vec::new();
        let mut syncs = Vec::new();
        for op in f.ops {
            match op {
                Op::Pass { color, resolve, depth, clear, clear_depth } => {
                    drop(pass.take());
                    pi += 1;
                    vbuf = 0;
                    let tw = self.qs.as_ref().and_then(|(s, _)| {
                        let (a, b) = (pi == 1, pi == npass);
                        (a || b).then(|| wgpu::RenderPassTimestampWrites { query_set: s, beginning_of_pass_write_index: a.then_some(0), end_of_pass_write_index: b.then_some(1) })
                    });
                    let p = enc.begin_render_pass(&wgpu::RenderPassDescriptor {
                        label: None,
                        color_attachments: &[Some(wgpu::RenderPassColorAttachment { view: &color, resolve_target: resolve.as_ref(),
                            ops: wgpu::Operations { load: if clear { wgpu::LoadOp::Clear(wgpu::Color::TRANSPARENT) } else { wgpu::LoadOp::Load }, store: wgpu::StoreOp::Store } })],
                        depth_stencil_attachment: depth.as_ref().map(|v| wgpu::RenderPassDepthStencilAttachment { view: v,
                            depth_ops: Some(wgpu::Operations { load: if clear_depth { wgpu::LoadOp::Clear(0.0) } else { wgpu::LoadOp::Load }, store: wgpu::StoreOp::Store }), stencil_ops: None }),
                        timestamp_writes: tw, occlusion_query_set: None,
                    });
                    let mut p = p.forget_lifetime();
                    p.set_index_buffer(self.ib.slice(..), wgpu::IndexFormat::Uint32);
                    pass = Some(p);
                }
                Op::End => drop(pass.take()),
                Op::Pipe(p) => if let Some(r) = &mut pass { r.set_pipeline(&p); },
                Op::Bind(i, b) => if let Some(r) = &mut pass { r.set_bind_group(i, &b, &[]); },
                Op::Uni(o) => if let Some(r) = &mut pass { r.set_bind_group(0, &self.ubg, &[o]); },
                Op::Scissor(s) => if let Some(r) = &mut pass { r.set_scissor_rect(s[0], s[1], s[2], s[3]); },
                Op::Tri { first, count, base } => if let Some(r) = &mut pass {
                    if vbuf != 1 { r.set_vertex_buffer(0, self.vb.slice(..)); vbuf = 1; }
                    r.draw_indexed(first..first + count, base, 0..1);
                },
                Op::Spr { first, count } => if let Some(r) = &mut pass {
                    if vbuf != 2 { r.set_vertex_buffer(0, self.sb.slice(..)); vbuf = 2; }
                    r.draw(0..6, first..first + count);
                },
                Op::Copy { src, dst, r } => {
                    drop(pass.take());
                    let o = wgpu::Origin3d { x: r[0], y: r[1], z: 0 };
                    enc.copy_texture_to_texture(
                        wgpu::TexelCopyTextureInfo { texture: &src, mip_level: 0, origin: o, aspect: wgpu::TextureAspect::All },
                        wgpu::TexelCopyTextureInfo { texture: &dst, mip_level: 0, origin: o, aspect: wgpu::TextureAspect::All },
                        wgpu::Extent3d { width: r[2], height: r[3], depth_or_array_layers: 1 });
                }
                Op::Read { src, r, done } => {
                    drop(pass.take());
                    reads.push((read_cmd(d, &mut enc, &src, r), r, done));
                }
                Op::Shown(s) => shown = Some(s),
                Op::Sync(s) => syncs.push(s),
            }
        }
        drop(pass);
        let mut mapped = None;
        if let (Some((s, b)), true) = (&self.qs, pi > 0) {
            enc.resolve_query_set(s, 0..2, b, 0);
            if self.qread.len() < 4 || self.qread[0].1.load(Acquire) {
                let rb = if self.qread.len() < 4 {
                    d.create_buffer(&wgpu::BufferDescriptor { label: None, size: 16, usage: B::MAP_READ | B::COPY_DST, mapped_at_creation: false })
                } else {
                    let (rb, _) = self.qread.remove(0);
                    {
                        let m = rb.slice(..).get_mapped_range();
                        let t: [u64; 2] = [u64::from_le_bytes(m[0..8].try_into().unwrap()), u64::from_le_bytes(m[8..16].try_into().unwrap())];
                        GPU_US.store((t[1].wrapping_sub(t[0]) as f64 * q.get_timestamp_period() as f64 / 1000.0) as u64, Relaxed);
                    }
                    rb.unmap();
                    rb
                };
                enc.copy_buffer_to_buffer(b, 0, &rb, 0, 16);
                mapped = Some(rb);
            }
        }
        let sub = q.submit(std::iter::once(enc.finish()));
        if let Some(rb) = mapped {
            let ok = Arc::new(AtomicBool::new(false));
            let k = ok.clone();
            rb.slice(..).map_async(wgpu::MapMode::Read, move |r| k.store(r.is_ok(), Release));
            self.qread.push((rb, ok));
        }
        self.subs.push(sub);
        if let Some(s) = shown {
            FRAMES.fetch_add(1, Relaxed);
            *SHOWN.lock().unwrap() = Some(s);
        }
        for (b, r, done) in reads { let _ = done.send(read_finish(d, b, r)); }
        if !syncs.is_empty() {
            d.poll(wgpu::Maintain::Wait);
            for s in syncs { let _ = s.send(()); }
        }
        // At most two frames on the GPU.
        if self.subs.len() > 2 {
            let s = self.subs.remove(0);
            d.poll(wgpu::Maintain::WaitForSubmissionIndex(s));
        } else {
            d.poll(wgpu::Maintain::Poll);
        }
    }
}

fn read_cmd(d: &wgpu::Device, enc: &mut wgpu::CommandEncoder, src: &wgpu::Texture, r: [u32; 4]) -> wgpu::Buffer {
    let bpr = (r[2] * 4 + 255) & !255;
    let b = d.create_buffer(&wgpu::BufferDescriptor { label: None, size: (bpr * r[3]) as u64, usage: wgpu::BufferUsages::COPY_DST | wgpu::BufferUsages::MAP_READ, mapped_at_creation: false });
    enc.copy_texture_to_buffer(
        wgpu::TexelCopyTextureInfo { texture: src, mip_level: 0, origin: wgpu::Origin3d { x: r[0], y: r[1], z: 0 }, aspect: wgpu::TextureAspect::All },
        wgpu::TexelCopyBufferInfo { buffer: &b, layout: wgpu::TexelCopyBufferLayout { offset: 0, bytes_per_row: Some(bpr), rows_per_image: None } },
        wgpu::Extent3d { width: r[2], height: r[3], depth_or_array_layers: 1 });
    b
}

fn read_finish(d: &wgpu::Device, b: wgpu::Buffer, r: [u32; 4]) -> Vec<u32> {
    b.slice(..).map_async(wgpu::MapMode::Read, |_| {});
    d.poll(wgpu::Maintain::Wait);
    let bpr = ((r[2] * 4 + 255) & !255) as usize;
    let m = b.slice(..).get_mapped_range();
    let mut out = Vec::with_capacity((r[2] * r[3]) as usize);
    for y in 0..r[3] as usize {
        out.extend(m[y * bpr..y * bpr + r[2] as usize * 4].chunks_exact(4).map(|c| u32::from_le_bytes(c.try_into().unwrap())));
    }
    out
}

// ---------------------------------------------------------------- texture cache

struct Content { img: Rc<Img>, amin: u32, amax: u32, bytes: usize, used: u64, mips: bool }

/// gen: newest block write that `content` includes; seen: `Hw::gen` when that was last checked.
struct TexRef { blocks: Vec<u16>, pages: Vec<u16>, gen: u64, seen: u64, content: u64, used: u64 }

#[derive(Hash, PartialEq, Eq, Clone, Copy)]
struct TexKey { tbp: u32, tbw: u32, psm: u32, w: i32, h: i32, texa: u32, pal: u64 }

/// What a draw samples.
struct Src { img: Rc<Img>, scale: [f32; 2], org: [f32; 2], dims: [f32; 2], mode: u32, cpu: bool, mips: bool, amin: u32, amax: u32, page: [i32; 4] }

pub struct Hw {
    gpu: Arc<Gpu>,
    t: Tables,
    tx: SyncSender<Frame>,
    fr: Frame,
    vram: *const u8,
    surfs: Vec<Surf>,
    depths: Vec<Depth>,
    own_s: [u16; 512],   // surface index + 1
    own_m: [u32; 512],   // blocks whose newest contents are on the GPU
    gens: Vec<u64>,      // per block: last CPU write
    page_gens: [u64; 512], // per page: newest of its blocks
    gen: u64,
    own_ver: u64,        // changes when a surface loses blocks
    bits32: [[u32; 8]; 4],
    bits16: [[u32; 4]; 8],
    refs: Map<TexKey, TexRef>,
    contents: Map<u64, Content>,
    tex_bytes: usize,
    pals: Map<u64, (Rc<Img>, u64)>,
    aux: Map<u64, wgpu::BindGroup>,  // palette hash -> group 2 without a target copy
    pipes: Map<PipeKey, wgpu::RenderPipeline>,
    blits: Map<(bool, u32), wgpu::RenderPipeline>,
    samplers: Vec<Option<wgpu::Sampler>>,
    black: Rc<Img>,
    lut: wgpu::TextureView,
    snap: Option<Rc<Img>>,
    ring: Vec<Rc<Img>>, ring_i: usize,
    pass: Option<(usize, usize)>,  // surface, depth + 1
    last_pipe: Option<PipeKey>,
    last_bind: [u64; 3],
    last_sc: [u32; 4],
    last_uni: Option<(u32, bool)>, // offset of the newest uniforms, bound in this pass
    frame: u64,
    out_w: u32, out_h: u32, pend: (u32, u32, u32),
    scale_set: i32, aa: u32, aniso: u16,
    blk: Vec<u16>,
    n_draw: u32, n_pass: u32, n_read: u32, n_tex: u32,
    stats: String,
    warned: u32,
    trace: bool,
}
unsafe impl Send for Hw {}

static HW: Mutex<Option<Box<Hw>>> = Mutex::new(None);

fn uid(i: &Rc<Img>) -> u64 { Rc::as_ptr(i) as u64 }

impl Hw {
    fn new(gpu: Arc<Gpu>) -> Self {
        let t = Tables::new(&gpu);
        let (tx, rx) = sync_channel::<Frame>(1);
        let ex = Exec::new(gpu.clone(), t.ubl.clone());
        std::thread::Builder::new().name("gs-gpu".into()).spawn(move || ex.run(rx)).expect("gs-gpu thread");
        let d = &gpu.device;
        let mut fr = Frame::default();
        let (btex, bview) = make_tex(d, 1, 1, 1, 1, RGBA8, wgpu::TextureUsages::TEXTURE_BINDING | wgpu::TextureUsages::COPY_DST);
        fr.uploads.push(Upload { tex: btex.clone(), levels: vec![(1, 1, vec![0])] });
        // PSMT8 texel -> pixel and byte of the same page seen as PSMCT32
        let mut at = [0u32; 2048];
        for y in 0..32 { for x in 0..64 { at[(unsafe { gs_hw_addr(0, 1, 0, x, y) } >> 2) as usize] = x | y << 8; } }
        let mut lut = Vec::with_capacity(128 * 64);
        for y in 0..64 { for x in 0..128 {
            let a = unsafe { gs_hw_addr(0, 2, 0x13, x, y) };
            lut.push(at[(a >> 2) as usize] | (a & 3) << 16);
        } }
        let (ltex, lview) = make_tex(d, 128, 64, 1, 1, wgpu::TextureFormat::Rgba8Uint, wgpu::TextureUsages::TEXTURE_BINDING | wgpu::TextureUsages::COPY_DST);
        fr.uploads.push(Upload { tex: ltex, levels: vec![(128, 64, lut)] });
        let mut bits32 = [[0; 8]; 4];
        for (y, r) in bits32.iter_mut().enumerate() { for (x, b) in r.iter_mut().enumerate() { *b = 1 << (unsafe { gs_hw_addr(0, 1, 0, x as u32 * 8, y as u32 * 8) } >> 8); } }
        let mut bits16 = [[0; 4]; 8];
        for (y, r) in bits16.iter_mut().enumerate() { for (x, b) in r.iter_mut().enumerate() { *b = 1 << (unsafe { gs_hw_addr(0, 1, 2, x as u32 * 16, y as u32 * 8) } >> 8); } }

        // scale = window | 1..8, aa = 1|2|4|8 samples, anisotropy = 1..16
        let scale_set = gpu::cfg("scale", "window").trim_end_matches('x').parse::<i32>().map(|v| v.clamp(1, 8)).unwrap_or(0);
        let mut aa = match gpu::cfg("aa", "4").trim_end_matches('x') { "off" => 1, s => s.parse::<u32>().unwrap_or(4) }.clamp(1, 8);
        let fl = gpu.adapter.get_texture_format_features(RGBA8).flags & gpu.adapter.get_texture_format_features(Z32).flags;
        let strict = wgpu::TextureFormatFeatureFlags::MULTISAMPLE_X4;
        while aa > 1 && !(aa.is_power_of_two() && match aa {
            2 => fl.contains(wgpu::TextureFormatFeatureFlags::MULTISAMPLE_X2), 4 => fl.contains(strict),
            _ => fl.contains(wgpu::TextureFormatFeatureFlags::MULTISAMPLE_X8) } && (aa == 4 || gpu.device.features().contains(wgpu::Features::TEXTURE_ADAPTER_SPECIFIC_FORMAT_FEATURES))) {
            aa -= 1;
        }
        let aniso = gpu::cfg_int("anisotropy", 8).clamp(1, 16) as u16;
        let black = Rc::new(Img { tex: btex, view: bview, w: 1, h: 1, bgs: Default::default() });
        let mut h = Hw {
            tx, fr, vram: std::ptr::null(), surfs: Vec::new(), depths: Vec::new(), own_s: [0; 512], own_m: [0; 512],
            gens: vec![1; 16384], page_gens: [1; 512], gen: 1, own_ver: 1, bits32, bits16, refs: Map::default(), contents: Map::default(), tex_bytes: 0,
            pals: Map::default(), aux: Map::default(), pipes: Map::default(), blits: Map::default(), samplers: vec![None; 8],
            black, lut: lview, snap: None, ring: Vec::new(), ring_i: 0, pass: None, last_pipe: None, last_bind: [0; 3], last_sc: [0; 4], last_uni: None,
            frame: 0, out_w: 640, out_h: 448, pend: (0, 0, 0), scale_set, aa, aniso, blk: vec![0; 16384],
            n_draw: 0, n_pass: 0, n_read: 0, n_tex: 0, stats: String::new(), warned: 0, trace: std::env::var("MOH_HW_TRACE").is_ok(), t, gpu,
        };
        h.warm_up();
        let (w, hh) = h.wanted();
        h.out_w = w; h.out_h = hh;
        println!("[GS] hardware renderer: {}x{} ({}), {}x MSAA, {}x anisotropic filtering", w, hh, if scale_set == 0 { "window".into() } else { format!("{}x", scale_set) }, aa, aniso);
        h
    }

    /// Create the pipelines the game is known to use, so that they do not stall the first frames.
    fn warm_up(&mut self) {
        for l in include_str!("gs_hw_pipes.txt").lines() {
            let v: Vec<u8> = l.split_whitespace().filter_map(|s| s.parse().ok()).collect();
            if v.len() != 9 { continue; }
            let samples = if v[6] > 1 { if self.aa == 1 { continue; } self.aa as u8 } else { 1 };
            let k = PipeKey { bout: v[0], blend: v[1], mask: v[2], zcmp: v[3], zwrite: v[4] != 0, depth: v[5] != 0, samples, spr: v[7] != 0, test: v[8] };
            if self.aa == 1 && k.test == 2 { continue; }
            let p = self.t.pipeline(&self.gpu.device, PipeKey { bout: 0, ..k });
            self.pipes.insert(PipeKey { bout: 0, ..k }, p);
        }
    }

    fn wanted(&self) -> (u32, u32) {
        let lim = self.gpu.device.limits().max_texture_dimension_2d;
        if self.scale_set > 0 { return (640 * self.scale_set as u32, 448 * self.scale_set as u32); }
        let (w, h) = (WANT_W.load(Relaxed), WANT_H.load(Relaxed));
        if w == 0 || h == 0 { return (640, 448); }
        (w.clamp(640, lim.min(5120)), h.clamp(448, lim.min(3584)))
    }

    fn warn(&mut self, bit: u32, msg: &str) {
        if self.warned & (1 << bit) == 0 { self.warned |= 1 << bit; println!("[GS-HW] {}", msg); }
    }

    // ------------------------------------------------------------ frame recording

    fn send(&mut self) {
        self.end_pass();
        let f = std::mem::take(&mut self.fr);
        self.last_uni = None;
        self.fr.vtx.reserve(f.vtx.len()); self.fr.idx.reserve(f.idx.len()); self.fr.ops.reserve(f.ops.len());
        self.fr.uni.reserve(f.uni.len()); self.fr.spr.reserve(f.spr.len());
        let _ = self.tx.send(f);
    }

    fn end_pass(&mut self) {
        if self.pass.take().is_some() || self.last_pipe.is_some() { self.fr.ops.push(Op::End); }
        self.forget_binds();
    }

    fn forget_binds(&mut self) {
        self.last_pipe = None;
        self.last_bind = [0; 3];
        self.last_sc = [u32::MAX; 4];
        if let Some(l) = &mut self.last_uni { l.1 = false; }
    }

    fn uni(&mut self, u: &U) -> u32 {
        let o = self.fr.uni.len();
        self.last_uni = None;
        self.fr.uni.extend_from_slice(bytes_of(std::slice::from_ref(u)));
        self.fr.uni.resize(o + U_STRIDE, 0);
        o as u32
    }

    /// Bind uniforms for a draw; those of the draw before are used again when nothing changed.
    fn bind_uni(&mut self, u: &U) {
        let b = bytes_of(std::slice::from_ref(u));
        let (o, bound) = match self.last_uni {
            Some((o, bound)) if &self.fr.uni[o as usize..o as usize + b.len()] == b => (o, bound),
            _ => (self.uni(u), false),
        };
        if !bound { self.fr.ops.push(Op::Uni(o)); }
        self.last_uni = Some((o, true));
    }

    fn sampler(&mut self, k: u32) -> wgpu::Sampler {
        if self.samplers[k as usize].is_none() {
            let m = |b| if k & b != 0 { wgpu::AddressMode::Repeat } else { wgpu::AddressMode::ClampToEdge };
            let l = wgpu::FilterMode::Linear;
            self.samplers[k as usize] = Some(self.gpu.device.create_sampler(&wgpu::SamplerDescriptor {
                address_mode_u: m(SMP_REPX), address_mode_v: m(SMP_REPY), mag_filter: l, min_filter: l,
                mipmap_filter: l, lod_max_clamp: if k & SMP_MIPS != 0 { 32.0 } else { 0.0 },
                anisotropy_clamp: if k & SMP_MIPS != 0 { self.aniso } else { 1 }, ..Default::default()
            }));
        }
        self.samplers[k as usize].clone().unwrap()
    }

    fn img_bind(&mut self, i: &Rc<Img>, k: u32) -> wgpu::BindGroup {
        if let Some((_, b)) = i.bgs.borrow().iter().find(|(s, _)| *s == k) { return b.clone(); }
        let s = self.sampler(k);
        let b = self.gpu.device.create_bind_group(&wgpu::BindGroupDescriptor { label: None, layout: &self.t.tbl, entries: &[
            wgpu::BindGroupEntry { binding: 0, resource: wgpu::BindingResource::TextureView(&i.view) },
            wgpu::BindGroupEntry { binding: 1, resource: wgpu::BindingResource::Sampler(&s) }] });
        i.bgs.borrow_mut().push((k, b.clone()));
        b
    }

    fn aux_group(&self, pal: &wgpu::TextureView, dst: &wgpu::TextureView) -> wgpu::BindGroup {
        self.gpu.device.create_bind_group(&wgpu::BindGroupDescriptor { label: None, layout: &self.t.abl, entries: &[
            wgpu::BindGroupEntry { binding: 0, resource: wgpu::BindingResource::TextureView(pal) },
            wgpu::BindGroupEntry { binding: 1, resource: wgpu::BindingResource::TextureView(dst) },
            wgpu::BindGroupEntry { binding: 2, resource: wgpu::BindingResource::TextureView(&self.lut) }] })
    }

    fn new_img(&self, w: u32, h: u32) -> Rc<Img> {
        let (tex, view) = make_tex(&self.gpu.device, w, h, 1, 1, RGBA8, wgpu::TextureUsages::RENDER_ATTACHMENT | wgpu::TextureUsages::TEXTURE_BINDING | wgpu::TextureUsages::COPY_SRC | wgpu::TextureUsages::COPY_DST);
        Rc::new(Img { tex, view, w, h, bgs: Default::default() })
    }

    fn data_img(&mut self, w: u32, h: u32, levels: Vec<(u32, u32, Vec<u32>)>) -> Rc<Img> {
        let (tex, view) = make_tex(&self.gpu.device, w, h, levels.len() as u32, 1, RGBA8, wgpu::TextureUsages::TEXTURE_BINDING | wgpu::TextureUsages::COPY_DST);
        self.fr.uploads.push(Upload { tex: tex.clone(), levels });
        Rc::new(Img { tex, view, w, h, bgs: Default::default() })
    }

    /// Copy rectangles (target pixels <- source pixels) into a render target.
    fn blit(&mut self, src: &Rc<Img>, dst: &wgpu::TextureView, dw: u32, dh: u32, samples: u32, clear: bool, boxf: Option<[f32; 2]>, rects: &[([f32; 4], [f32; 4])]) {
        self.end_pass();
        let first = self.fr.spr.len() as u32;
        let (sw, sh) = (src.w as f32, src.h as f32);
        for (r, s) in rects { self.fr.spr.push(GsHwSpr { r: *r, uv: [s[0] / sw, s[1] / sh, s[2] / sw, s[3] / sh], ..Default::default() }); }
        let u = self.uni(&U { inv: [2.0 / dw as f32, 2.0 / dh as f32], tscale: boxf.unwrap_or([1.0; 2]), ..Default::default() });
        let k = (boxf.is_some(), samples);
        if !self.blits.contains_key(&k) { let p = self.t.blit_pipeline(&self.gpu.device, k.0, k.1); self.blits.insert(k, p); }
        let bg = self.img_bind(src, 0);
        let aux = self.aux0();
        let ops = &mut self.fr.ops;
        ops.push(Op::Pass { color: dst.clone(), resolve: None, depth: None, clear, clear_depth: false });
        ops.push(Op::Pipe(self.blits[&k].clone()));
        ops.push(Op::Uni(u));
        ops.push(Op::Bind(1, bg));
        ops.push(Op::Bind(2, aux));
        ops.push(Op::Spr { first, count: rects.len() as u32 });
        ops.push(Op::End);
        self.n_pass += 1;
    }

    fn aux0(&mut self) -> wgpu::BindGroup {
        if let Some(b) = self.aux.get(&0) { return b.clone(); }
        let b = self.aux_group(&self.black.view, &self.black.view);
        self.aux.insert(0, b.clone());
        b
    }

    // ------------------------------------------------------------ surfaces

    fn page_h(c16: u32) -> u32 { if c16 != 0 { 64 } else { 32 } }

    fn surface(&mut self, fbp: u32, fbw: u32, c16: u32, need_h: u32) -> usize {
        let fbw = fbw.max(1);
        if let Some(i) = self.surfs.iter().position(|s| s.fbp == fbp && s.fbw == fbw && s.c16 == c16) {
            if need_h > self.surfs[i].gh { self.regrow(i, (need_h + 63) & !63); }
            return i;
        }
        let gw = fbw * 64;
        let gh = if fbw >= 8 { need_h.max(448) } else { (need_h.max(64) + 63) & !63 };
        let (sx, sy) = self.scale_of(fbw);
        let img = self.new_img((gw as f32 * sx).round() as u32, (gh as f32 * sy).round() as u32);
        self.fr.ops.reserve(2);
        self.end_pass();
        self.fr.ops.push(Op::Pass { color: img.view.clone(), resolve: None, depth: None, clear: true, clear_depth: false });
        self.fr.ops.push(Op::End);
        self.surfs.push(Surf { fbp, fbw, c16, gw, gh, sx, sy, img, ms: None, ms_dirty: false, native: None, native_ver: 0, ver: 1, used_depth: false, held: ([0; 4], 0) });
        self.surfs.len() - 1
    }

    fn scale_of(&self, fbw: u32) -> (f32, f32) {
        if fbw >= 8 { (self.out_w as f32 / 640.0, self.out_h as f32 / 448.0) } else { (1.0, 1.0) }
    }

    /// Reallocate with another height or scale and keep the contents.
    fn regrow(&mut self, i: usize, gh: u32) {
        self.resolve(i);
        let (sx, sy) = self.scale_of(self.surfs[i].fbw);
        let old = self.surfs[i].img.clone();
        let (ogh, gw, osx, osy) = (self.surfs[i].gh, self.surfs[i].gw, self.surfs[i].sx, self.surfs[i].sy);
        let img = self.new_img((gw as f32 * sx).round() as u32, (gh as f32 * sy).round() as u32);
        let hh = ogh.min(gh) as f32;
        self.blit(&old, &img.view, img.w, img.h, 1, true, None, &[([0.0, 0.0, gw as f32 * sx, hh * sy], [0.0, 0.0, gw as f32 * osx, hh * osy])]);
        let s = &mut self.surfs[i];
        s.img = img; s.gh = gh; s.sx = sx; s.sy = sy; s.native = None; s.ver += 1;
        let had = s.ms.take().is_some();
        if had { self.promote(i); }
    }

    /// Give a surface a multisampled copy (it is about to receive depth-tested geometry).
    fn promote(&mut self, i: usize) {
        if self.aa < 2 || self.surfs[i].ms.is_some() { return; }
        let img = self.surfs[i].img.clone();
        let (tex, view) = make_tex(&self.gpu.device, img.w, img.h, 1, self.aa, RGBA8, wgpu::TextureUsages::RENDER_ATTACHMENT);
        let r = [0.0, 0.0, img.w as f32, img.h as f32];
        self.blit(&img, &view, img.w, img.h, self.aa, true, None, &[(r, r)]);
        self.surfs[i].ms = Some((tex, view));
        self.surfs[i].ms_dirty = false;
    }

    fn resolve(&mut self, i: usize) {
        if !self.surfs[i].ms_dirty { return; }
        self.end_pass();
        let s = &mut self.surfs[i];
        s.ms_dirty = false;
        let v = s.ms.as_ref().unwrap().1.clone();
        self.fr.ops.push(Op::Pass { color: v, resolve: Some(s.img.view.clone()), depth: None, clear: false, clear_depth: false });
        self.fr.ops.push(Op::End);
        self.n_pass += 1;
    }

    /// 1x view of a surface, for small targets and readback.
    fn native(&mut self, i: usize) -> Rc<Img> {
        self.resolve(i);
        let s = &self.surfs[i];
        if s.img.w == s.gw && s.img.h == s.gh { return s.img.clone(); }
        if let (Some(n), true) = (&s.native, s.native_ver == s.ver) { return n.clone(); }
        let (src, gw, gh, sx, sy, ver) = (s.img.clone(), s.gw, s.gh, s.sx, s.sy, s.ver);
        let n = match &s.native { Some(n) => n.clone(), None => self.new_img(gw, gh) };
        self.blit(&src, &n.view, gw, gh, 1, false, Some([sx, sy]), &[([0.0, 0.0, gw as f32, gh as f32], [0.0, 0.0, gw as f32 * sx, gh as f32 * sy])]);
        let s = &mut self.surfs[i];
        s.native = Some(n.clone());
        s.native_ver = ver;
        n
    }

    /// Draw rectangles (GS pixels of the surface <- source pixels) into surface i.
    fn put(&mut self, i: usize, src: &Rc<Img>, rects: &[([f32; 4], [f32; 4])]) {
        let s = &self.surfs[i];
        let (sx, sy, w, h) = (s.sx, s.sy, s.img.w, s.img.h);
        let r: Vec<_> = rects.iter().map(|(d, q)| ([(d[0] * sx).round(), (d[1] * sy).round(), (d[2] * sx).round(), (d[3] * sy).round()], *q)).collect();
        let (view, samples) = match &s.ms { Some((_, v)) => (v.clone(), self.aa), None => (s.img.view.clone(), 1) };
        if s.ms.is_some() { self.surfs[i].ms_dirty = true; }
        self.surfs[i].ver += 1;
        self.blit(src, &view, w, h, samples, false, None, &r);
    }

    /// Blocks of one page (of surface kind c16) that a rectangle relative to the page touches.
    fn block_mask(&self, c16: u32, x0: i32, y0: i32, x1: i32, y1: i32) -> u32 {
        let ph = Self::page_h(c16) as i32;
        let (x0, y0, x1, y1) = (x0.max(0), y0.max(0), x1.min(64), y1.min(ph));
        if x0 >= x1 || y0 >= y1 { return 0; }
        if x0 == 0 && y0 == 0 && x1 == 64 && y1 == ph { return !0; }
        let mut m = 0;
        for by in y0 / 8..=(y1 - 1) / 8 {
            if c16 != 0 { for bx in x0 / 16..=(x1 - 1) / 16 { m |= self.bits16[by as usize][bx as usize]; } }
            else { for bx in x0 / 8..=(x1 - 1) / 8 { m |= self.bits32[by as usize][bx as usize]; } }
        }
        m
    }

    /// Make surface i hold the newest contents of a rectangle. `over`: the caller replaces every
    /// pixel of it, nothing has to be loaded.
    fn load(&mut self, i: usize, r: [i32; 4], over: bool) {
        let (fbp, fbw, c16, gw, gh) = { let s = &self.surfs[i]; (s.fbp, s.fbw, s.c16, s.gw as i32, s.gh as i32) };
        let r = [r[0].max(0), r[1].max(0), r[2].min(gw), r[3].min(gh)];
        if r[0] >= r[2] || r[1] >= r[3] { return; }
        let h = &self.surfs[i].held;
        if h.1 == self.own_ver && h.0[0] <= r[0] && h.0[1] <= r[1] && h.0[2] >= r[2] && h.0[3] >= r[3] { return; }
        self.load_rect(i, r, over, (fbp, fbw, c16, gh));
        // Remember the larger rectangle: most draws lie inside an earlier one.
        let v = self.own_ver;
        let h = &mut self.surfs[i].held;
        let area = |r: &[i32; 4]| (r[2] - r[0]) * (r[3] - r[1]);
        if h.1 != v || area(&h.0) < area(&r) { *h = (r, v); }
    }

    fn load_rect(&mut self, i: usize, r: [i32; 4], over: bool, (fbp, fbw, c16, gh): (u32, u32, u32, i32)) {
        let ph = Self::page_h(c16) as i32;
        let mut miss: Vec<(i32, i32, u32)> = Vec::new();
        for py in r[1] / ph..=(r[3] - 1) / ph {
            for px in r[0] / 64..=(r[2] - 1) / 64 {
                let p = ((fbp as i32 + py * fbw as i32 + px) & 511) as usize;
                let (ox, oy) = (px * 64, py * ph);
                let need = self.block_mask(c16, r[0] - ox, r[1] - oy, r[2] - ox, r[3] - oy);
                if self.own_s[p] == i as u16 + 1 && self.own_m[p] & need == need { continue; }
                // blocks that are replaced completely
                let full = if over { self.inner_mask(c16, r, ox, oy) } else { 0 };
                if self.own_s[p] != i as u16 + 1 {
                    let (o, om) = (self.own_s[p], self.own_m[p]);
                    self.own_s[p] = i as u16 + 1;
                    self.own_m[p] = 0;
                    if om != 0 { self.own_ver += 1; }
                    if o != 0 && om & !full != 0 { self.transfer(o as usize - 1, i, p as u32, om, ox, oy); }
                }
                let m = need & !self.own_m[p] & !full;
                if m != 0 { miss.push((px, py, m)); }
                self.own_m[p] |= need;
            }
        }
        if miss.is_empty() { return; }
        let x0 = miss.iter().map(|m| m.0).min().unwrap() * 64;
        let x1 = miss.iter().map(|m| m.0).max().unwrap() * 64 + 64;
        let y0 = miss.iter().map(|m| m.1).min().unwrap() * ph;
        let y1 = ((miss.iter().map(|m| m.1).max().unwrap() + 1) * ph).min(gh);
        let (w, h) = (x1 - x0, y1 - y0);
        let mut px = vec![0u32; (w * h) as usize];
        unsafe {
            if c16 != 0 { gs_hw_decode(fbp * 32, fbw, c16, x0, y0, w, h, std::ptr::null(), 0x8000, px.as_mut_ptr()); }
            else { gs_hw_read_rect(fbp * 32, fbw, 0, x0, y0, w, h, px.as_mut_ptr()); }
        }
        let img = self.data_img(w as u32, h as u32, vec![(w as u32, h as u32, px)]);
        let mut rects = Vec::new();
        for (pgx, pgy, m) in miss {
            let (ox, oy) = (pgx * 64, pgy * ph);
            let mut add = |a: i32, b: i32, c: i32, d: i32| {
                let d = d.min(gh);
                if b < d { rects.push(([a as f32, b as f32, c as f32, d as f32], [(a - x0) as f32, (b - y0) as f32, (c - x0) as f32, (d - y0) as f32])); }
            };
            if m == !0 { add(ox, oy, ox + 64, oy + ph); continue; }
            let bw = if c16 != 0 { 16 } else { 8 };
            for by in 0..ph / 8 { for bx in 0..64 / bw {
                let bit = if c16 != 0 { self.bits16[by as usize][bx as usize] } else { self.bits32[by as usize][bx as usize] };
                if m & bit != 0 { add(ox + bx * bw, oy + by * 8, ox + bx * bw + bw, oy + by * 8 + 8); }
            } }
        }
        self.put(i, &img, &rects);
    }

    /// Blocks of the page at (ox, oy) that lie completely inside r.
    fn inner_mask(&self, c16: u32, r: [i32; 4], ox: i32, oy: i32) -> u32 {
        let bw = if c16 != 0 { 16 } else { 8 };
        self.block_mask(c16, (r[0] - ox + bw - 1).div_euclid(bw) * bw, (r[1] - oy + 7).div_euclid(8) * 8, (r[2] - ox).div_euclid(bw) * bw, (r[3] - oy).div_euclid(8) * 8)
    }

    /// Page p changes hands between two surfaces: copy it.
    fn transfer(&mut self, from: usize, to: usize, p: u32, mask: u32, dx: i32, dy: i32) {
        let f = &self.surfs[from];
        let k = p.wrapping_sub(f.fbp) & 511;
        let (sx, sy) = ((k % f.fbw * 64) as f32, (k / f.fbw * 32) as f32);
        if f.c16 != 0 || self.surfs[to].c16 != 0 || sy as u32 >= f.gh {
            self.warn(0, "a page changed between 16-bit and 32-bit surfaces");
            return;
        }
        let (fsx, fsy) = (f.sx, f.sy);
        let big = self.surfs[to].fbw >= 8;
        let (img, fsx, fsy) = if big { self.resolve(from); (self.surfs[from].img.clone(), fsx, fsy) } else { (self.native(from), 1.0, 1.0) };
        self.own_m[p as usize] = mask;
        let mut rects = Vec::new();
        let (dx, dy) = (dx as f32, dy as f32);
        if mask == !0 {
            rects.push(([dx, dy, dx + 64.0, dy + 32.0], [sx * fsx, sy * fsy, (sx + 64.0) * fsx, (sy + 32.0) * fsy]));
        } else {
            for by in 0..4 { for bx in 0..8 { if mask & self.bits32[by][bx] != 0 {
                let (ax, ay) = (bx as f32 * 8.0, by as f32 * 8.0);
                rects.push(([dx + ax, dy + ay, dx + ax + 8.0, dy + ay + 8.0], [(sx + ax) * fsx, (sy + ay) * fsy, (sx + ax + 8.0) * fsx, (sy + ay + 8.0) * fsy]));
            } } }
        }
        self.put(to, &img, &rects);
    }

    fn cpu_wrote(&mut self, bp: u32, bw: u32, psm: u32, x: i32, y: i32, w: i32, h: i32) {
        let n = unsafe { gs_hw_blocks(bp, bw, psm, x, y, w, h, self.blk.as_mut_ptr(), 16384) } as usize;
        self.gen += 1;
        for k in 0..n {
            let b = self.blk[k] as usize;
            self.gens[b] = self.gen;
            self.page_gens[b >> 5] = self.gen;
            if self.own_m[b >> 5] & (1 << (b & 31)) != 0 { self.own_m[b >> 5] &= !(1 << (b & 31)); self.own_ver += 1; }
        }
    }

    fn gpu_owned(&mut self, bp: u32, bw: u32, psm: u32, x: i32, y: i32, w: i32, h: i32) -> bool {
        let n = unsafe { gs_hw_blocks(bp, bw, psm, x, y, w, h, self.blk.as_mut_ptr(), 16384) } as usize;
        self.blk[..n].iter().any(|&b| self.own_m[b as usize >> 5] & (1 << (b & 31)) != 0)
    }

    fn read_back(&mut self, bp: u32, bw: u32, psm: u32, x: i32, y: i32, w: i32, h: i32) {
        let n = unsafe { gs_hw_blocks(bp, bw, psm, x, y, w, h, self.blk.as_mut_ptr(), 16384) } as usize;
        let mut pages: Vec<usize> = self.blk[..n].iter().filter(|&&b| self.own_m[b as usize >> 5] & (1 << (b & 31)) != 0).map(|&b| b as usize >> 5).collect();
        pages.sort_unstable();
        pages.dedup();
        if pages.is_empty() { return; }
        self.n_read += 1;
        let mut by_surf: Map<usize, Vec<usize>> = Map::default();
        for p in pages { by_surf.entry(self.own_s[p] as usize - 1).or_default().push(p); }
        let mut waits = Vec::new();
        for (s, pages) in by_surf {
            let img = self.native(s);
            self.end_pass();
            let (tx, rx) = std::sync::mpsc::channel();
            self.fr.ops.push(Op::Read { src: img.tex.clone(), r: [0, 0, img.w, img.h], done: tx });
            waits.push((s, pages, img.w, rx));
        }
        self.send();
        for (s, pages, iw, rx) in waits {
            let Ok(px) = rx.recv() else { continue };
            let (fbp, fbw, c16) = { let s = &self.surfs[s]; (s.fbp, s.fbw, s.c16) };
            let ph = Self::page_h(c16);
            let (bw, psm) = if c16 != 0 { (16, c16) } else { (8, 0) };
            for p in pages {
                let k = (p as u32).wrapping_sub(fbp) & 511;
                let (ox, oy) = (k % fbw * 64, k / fbw * ph);
                for by in 0..ph / 8 { for bx in 0..64 / bw {
                    let bit = if c16 != 0 { self.bits16[by as usize][bx as usize] } else { self.bits32[by as usize][bx as usize] };
                    if self.own_m[p] & bit == 0 { continue; }
                    let (x, y) = (ox + bx * bw, oy + by * 8);
                    let mut raw = [0u32; 128];
                    for j in 0..8 { for i in 0..bw {
                        let c = px[((y + j) * iw + x + i) as usize];
                        raw[(j * bw + i) as usize] = if c16 == 0 { c } else { (c >> 3 & 31) | (c >> 11 & 31) << 5 | (c >> 19 & 31) << 10 | (c >> 31) << 15 };
                    } }
                    unsafe { gs_hw_write_rect(fbp * 32, fbw, psm, x as i32, y as i32, bw as i32, 8, raw.as_ptr()); }
                } }
                self.gen += 1;
                for b in 0..32 { if self.own_m[p] >> b & 1 != 0 { self.gens[p * 32 + b] = self.gen; } }
                self.page_gens[p] = self.gen;
                self.own_ver += 1;
                self.own_m[p] = 0;
            }
        }
    }

    // ------------------------------------------------------------ textures

    fn tex_key(d: &GsHwDraw, w: i32, h: i32) -> TexKey { TexKey { tbp: d.tbp, tbw: d.tbw, psm: d.tpsm, w, h, texa: d.texa, pal: d.pal_hash } }

    /// The texture is known and nothing in its pages is on the GPU: no need to look at its blocks.
    fn all_cpu(&self, k: &TexKey) -> bool { self.refs.get(k).map_or(false, |r| r.pages.iter().all(|&p| self.own_m[p as usize] == 0)) }

    fn cpu_texture(&mut self, d: &GsHwDraw, w: i32, h: i32) -> Src {
        let k = Self::tex_key(d, w, h);
        let frame = self.frame;
        if !self.refs.contains_key(&k) {
            let n = unsafe { gs_hw_blocks(d.tbp, d.tbw, d.tpsm, 0, 0, w, h, self.blk.as_mut_ptr(), 16384) } as usize;
            let blocks = self.blk[..n].to_vec();
            let mut pages: Vec<u16> = blocks.iter().map(|b| b >> 5).collect();
            pages.sort_unstable();
            pages.dedup();
            self.refs.insert(k, TexRef { blocks, pages, gen: 0, seen: 0, content: 0, used: frame });
        }
        let r = self.refs.get_mut(&k).unwrap();
        r.used = frame;
        if r.pages.iter().any(|&p| self.page_gens[p as usize] > r.seen) {
            let newest = r.blocks.iter().map(|&b| self.gens[b as usize]).max().unwrap_or(0);
            if newest > r.gen {
                let seed = d.pal_hash ^ ((w as u64) << 48 | (h as u64) << 32 | (d.tbw as u64) << 16 | (d.tpsm as u64) << 8 | (d.tbp as u64 & 31)).wrapping_mul(0xC2B2_AE3D_27D4_EB4F) ^ (d.texa as u64) << 7;
                r.content = unsafe { gs_hw_hash_blocks(r.blocks.as_ptr(), r.blocks.len() as u32, seed) };
                r.gen = newest;
            }
            r.seen = self.gen;
        }
        let id = r.content;
        if !self.contents.contains_key(&id) {
            let mut px = vec![0u32; (w * h) as usize];
            unsafe { gs_hw_decode(d.tbp, d.tbw, d.tpsm, 0, 0, w, h, d.pal, d.texa, px.as_mut_ptr()); }
            let (mut lo, mut hi) = (255, 0);
            for p in &px { let a = p >> 24; lo = lo.min(a); hi = hi.max(a); }
            let mut levels = vec![(w as u32, h as u32, px)];
            let mips = self.enhanced() && w >= 16 && h >= 16;
            while mips && levels.last().unwrap().0 > 1 && levels.last().unwrap().1 > 1 { let n = halve(levels.last().unwrap()); levels.push(n); }
            let img = self.data_img(w as u32, h as u32, levels);
            let bytes = (w * h) as usize * 16 / 3;
            self.tex_bytes += bytes;
            self.n_tex += 1;
            self.contents.insert(id, Content { img, amin: lo, amax: hi, bytes, used: frame, mips });
        }
        let c = self.contents.get_mut(&id).unwrap();
        c.used = frame;
        Src { img: c.img.clone(), scale: [1.0; 2], org: [0.0; 2], dims: [w as f32, h as f32], mode: 0, cpu: true, mips: c.mips, amin: c.amin, amax: c.amax, page: [0; 4] }
    }

    /// Mipmaps and anisotropic filtering: not wanted when comparing with the software renderer.
    fn enhanced(&self) -> bool { self.aniso > 1 && self.out_w > 640 }

    fn evict(&mut self) {
        let f = self.frame;
        if f % 64 == 0 { self.refs.retain(|_, r| r.used + 240 > f); }
        // Textures of the last screen, movie or level: gone after ten seconds without use.
        if f % 64 == 32 && self.tex_bytes > 64 << 20 {
            let mut freed = 0;
            self.contents.retain(|_, c| { let keep = c.used + 600 > f; if !keep { freed += c.bytes; } keep });
            self.tex_bytes -= freed;
        }
        const BUDGET: usize = 384 << 20;
        if self.tex_bytes > BUDGET {
            let mut v: Vec<(u64, u64, usize)> = self.contents.iter().filter(|(_, c)| c.used + 2 < f).map(|(k, c)| (c.used, *k, c.bytes)).collect();
            v.sort_unstable();
            for (_, k, b) in v {
                if self.tex_bytes < BUDGET * 3 / 4 { break; }
                self.contents.remove(&k);
                self.tex_bytes -= b;
            }
        }
        if self.pals.len() > 512 {
            let aux = &mut self.aux;
            self.pals.retain(|k, v| { let keep = v.1 + 240 > f; if !keep { aux.remove(k); } keep });
        }
    }

    fn palette(&mut self, d: &GsHwDraw) -> (Rc<Img>, u64) {
        let f = self.frame;
        if let Some(p) = self.pals.get_mut(&d.pal_hash) { p.1 = f; return (p.0.clone(), d.pal_hash); }
        let mut px = vec![0u32; 256];
        if !d.pal.is_null() { px[..d.pal_n as usize].copy_from_slice(unsafe { std::slice::from_raw_parts(d.pal, d.pal_n as usize) }); }
        let i = self.data_img(256, 1, vec![(256, 1, px)]);
        self.pals.insert(d.pal_hash, (i.clone(), f));
        (i, d.pal_hash)
    }

    /// Resolve the texture of a draw to GS memory or to a surface. `big`: the target is scaled.
    fn source(&mut self, d: &GsHwDraw, target: usize) -> Src {
        let size = |wm: u32, s: i32, mn: i32, mx: i32| match wm { 2 => (mx + 1).clamp(1, s.max(1)), 3 => ((mn | mx) + 1).min(1024), _ => s };
        let (w, h) = (size(d.wms, d.tw, d.minu, d.maxu), size(d.wmt, d.th, d.minv, d.maxv));
        let used = |wm: u32, lo: f32, hi: f32, n: i32| -> (i32, i32) {
            if wm == 3 || (wm == 0 && (lo < 0.0 || hi > n as f32)) || !lo.is_finite() || !hi.is_finite() { return (0, n); }
            let m = if d.flags & BILINEAR != 0 { 0.5 } else { 0.0 };
            let a = ((lo - m).floor().max(0.0) as i32).min(n - 1);
            (a, ((hi + m).ceil().max(1.0) as i32).clamp(a + 1, n))
        };
        let (x0, x1) = used(d.wms, d.uvb[0], d.uvb[2], w);
        let (y0, y1) = used(d.wmt, d.uvb[1], d.uvb[3], h);
        if self.all_cpu(&Self::tex_key(d, w, h)) || !self.gpu_owned(d.tbp, d.tbw, d.tpsm, x0, y0, x1 - x0, y1 - y0) { return self.cpu_texture(d, w, h); }

        let mode = match d.tpsm { 0 | 1 | 0x30 | 0x31 => 0, 0x1B => 1, 0x24 => 2, 0x2C => 3, 0x13 => 4, 2 | 10 => 5, _ => 9 };
        if d.tbp & 31 != 0 || mode == 9 || d.tpsm >= 0x30 {
            self.warn(1, &format!("texture {:X}/{} psm {:X} overlaps a render target: read back", d.tbp, d.tbw, d.tpsm));
            self.read_back(d.tbp, d.tbw, d.tpsm, 0, 0, w, h);
            return self.cpu_texture(d, w, h);
        }
        let n = unsafe { gs_hw_blocks(d.tbp, d.tbw, d.tpsm, x0, y0, x1 - x0, y1 - y0, self.blk.as_mut_ptr(), 16384) } as usize;
        let first = self.blk[..n].iter().find(|&&b| self.own_m[b as usize >> 5] & (1 << (b & 31)) != 0).map(|&b| b as usize >> 5).unwrap();
        let owner = self.own_s[first] as usize - 1;
        let page = d.tbp / 32;
        let c16 = if mode == 5 { d.tpsm } else { 0 };
        let tbw = d.tbw.max(1);
        let mut src = Src { img: self.black.clone(), scale: [1.0; 2], org: [0.0; 2], dims: [1.0; 2], mode, cpu: false, mips: false, amin: 0, amax: 255, page: [0; 4] };
        let i;
        if mode == 4 {
            // PSMT8 over a 32-bit surface: pages are 128x64 texels <-> 64x32 pixels
            let half = ((tbw + 1) >> 1).max(1) as i32;
            let last = page as i32 + (y1 - 1) / 64 * half + (x1 - 1) / 128;
            let so = &self.surfs[owner];
            let off = page as i32 - so.fbp as i32;
            if off < 0 || so.c16 != 0 {
                self.warn(2, "8-bit texture over a render target with an unusual layout: read back");
                self.read_back(d.tbp, d.tbw, d.tpsm, 0, 0, w, h);
                return self.cpu_texture(d, w, h);
            }
            let fbw = so.fbw as i32;
            i = owner;
            let bottom = ((last - so.fbp as i32) / fbw + 1) * 32;
            let _ = self.surface(self.surfs[i].fbp, fbw as u32, 0, bottom as u32);
            for ty in y0 / 64..=(y1 - 1) / 64 { for tx in x0 / 128..=(x1 - 1) / 128 {
                let k = off + ty * half + tx;
                let (px, py) = (k % fbw * 64, k / fbw * 32);
                self.load(i, [px, py, px + 64, py + 32], false);
            } }
            src.page = [off, half, fbw, 0];
        } else {
            let so = &self.surfs[owner];
            let ph = Self::page_h(so.c16) as i32;
            let off = page.wrapping_sub(so.fbp) & 511;
            let (ox, oy) = ((off % so.fbw * 64) as i32, (off / so.fbw) as i32 * ph);
            let same = so.fbw == tbw && (so.c16 != 0) == (c16 != 0) && ox + x1 <= so.gw as i32 && oy + y1 <= 1024;
            if same {
                i = owner;
                if oy + y1 > so.gh as i32 { let (a, b, c) = (so.fbp, so.fbw, so.c16); self.surface(a, b, c, (oy + y1) as u32); }
                src.org = [ox as f32, oy as f32];
                self.load(i, [ox + x0, oy + y0, ox + x1, oy + y1], false);
            } else {
                i = self.surface(page, tbw, c16, y1 as u32);
                self.load(i, [x0, y0, x1, y1], false);
            }
        }
        let big = self.surfs[target].fbw >= 8;
        if big { self.resolve(i); src.img = self.surfs[i].img.clone(); src.scale = [self.surfs[i].sx, self.surfs[i].sy]; }
        else { src.img = self.native(i); }
        let s = &self.surfs[i];
        src.dims = [s.gw as f32, s.gh as f32];
        // Sampling the target itself: use a copy (a multisampled target has one already).
        if i == target && s.ms.is_none() && Rc::ptr_eq(&src.img, &s.img) {
            let o = src.org;
            src.img = self.snapshot(target, [o[0] as i32 + x0, o[1] as i32 + y0, o[0] as i32 + x1, o[1] as i32 + y1]);
        }
        src
    }

    fn snapshot(&mut self, i: usize, r: [i32; 4]) -> Rc<Img> {
        self.resolve(i);
        self.end_pass();
        let s = &self.surfs[i];
        let img = s.img.clone();
        let x0 = ((r[0] as f32 * s.sx).floor() as i32 - 1).max(0) as u32;
        let y0 = ((r[1] as f32 * s.sy).floor() as i32 - 1).max(0) as u32;
        let x1 = ((r[2] as f32 * s.sx).ceil() as u32 + 1).min(img.w);
        let y1 = ((r[3] as f32 * s.sy).ceil() as u32 + 1).min(img.h);
        let n = match self.snap.take() { Some(n) if n.w == img.w && n.h == img.h => n, _ => self.new_img(img.w, img.h) };
        self.snap = Some(n.clone());
        if x0 < x1 && y0 < y1 { self.fr.ops.push(Op::Copy { src: img.tex.clone(), dst: n.tex.clone(), r: [x0, y0, x1 - x0, y1 - y0] }); }
        n
    }

    // ------------------------------------------------------------ drawing

    /// A small target that lies inside a larger surface of the same width (the game splits bloom
    /// targets into single pages): draw into that surface instead of moving its pages back and forth.
    fn host(&self, fbp: u32, fbw: u32, c16: u32, bb: [i32; 4]) -> (u32, i32, i32) {
        let o = self.own_s[fbp as usize & 511] as usize;
        if o != 0 && fbw != 0 && fbw < 8 {
            let s = &self.surfs[o - 1];
            if s.fbp < fbp && s.fbw == fbw && s.c16 == c16 {
                let k = fbp - s.fbp;
                let (x, y) = ((k % fbw * 64) as i32, (k / fbw * Self::page_h(c16)) as i32);
                if x + bb[2] <= s.gw as i32 && y + bb[3] <= s.gh as i32 { return (s.fbp, x, y); }
            }
        }
        (fbp, 0, 0)
    }

    fn depth(&mut self, zbp: u32, s: usize) -> usize {
        let (w, h, n) = (self.surfs[s].img.w, self.surfs[s].img.h, if self.surfs[s].ms.is_some() { self.aa } else { 1 });
        if let Some(i) = self.depths.iter().position(|z| z.zbp == zbp && z.w == w && z.h == h && z.samples == n) { return i; }
        let (_, view) = make_tex(&self.gpu.device, w, h, 1, n, Z32, wgpu::TextureUsages::RENDER_ATTACHMENT);
        self.depths.push(Depth { zbp, w, h, samples: n, view, fresh: true });
        self.depths.len() - 1
    }

    fn draw(&mut self, d: &GsHwDraw) {
        let bb = d.bb;
        let own = self.trace && d.flags & TEX != 0 && self.gpu_owned(d.tbp, d.tbw, d.tpsm, 0, 0, d.tw, d.th);
        if self.trace && (d.fbw < 8 || own) {
            println!("[T] f{} #{} fb={:X}/{} psm{:X} m={:08X} bb={:?} T={:X}/{}/{:X} {}x{} wm{}{} r={:?} uv={:?} fx{}{} al={:02X}/{:02X} test={:X} zt{} fl={:X} nv{} ns{} a{}..{} own={}", self.frame, self.n_draw, d.fbp, d.fbw, d.fpsm, d.fbmsk, bb,
                d.tbp, d.tbw, d.tpsm, d.tw, d.th, d.wms, d.wmt, [d.minu, d.maxu, d.minv, d.maxv], d.uvb, d.tfx, d.tcc, d.alpha, d.fix, d.test, d.ztst, d.flags, d.nv, d.nspr, d.amin, d.amax, own);
        }
        if bb[0] >= bb[2] || bb[1] >= bb[3] { return; }
        let spr = d.flags & SPRITE != 0;
        // Sprites that sample their own target read what the previous ones wrote (the game averages
        // its sun visibility probe that way): draw them one by one.
        if spr && d.nspr > 1 && d.flags & TEX != 0 && d.tbp == d.fbp * 32 && d.tbw == d.fbw {
            for i in 0..d.nspr as usize {
                let s = unsafe { &*d.spr.add(i) };
                let mut e = unsafe { std::ptr::read(d) };
                let (r, t) = (s.r, s.uv);
                e.bb = [bb[0].max(r[0].min(r[2]).floor() as i32), bb[1].max(r[1].min(r[3]).floor() as i32), bb[2].min(r[0].max(r[2]).ceil() as i32), bb[3].min(r[1].max(r[3]).ceil() as i32)];
                e.uvb = [t[0].min(t[2]), t[1].min(t[3]), t[0].max(t[2]), t[1].max(t[3])];
                e.spr = s;
                e.nspr = 1;
                self.draw(&e);
            }
            return;
        }
        self.n_draw += 1;
        let c16 = match d.fpsm { 2 | 0xA => d.fpsm, 0x32 | 0x3A => d.fpsm, _ => 0 };
        let rgb24 = d.fpsm & 0xF == 1;
        // which channels are written
        let m = d.fbmsk;
        let mut cmask = 0u32;
        let mut partial = false;
        for ch in 0..4 {
            let v = m >> (ch * 8) & 255;
            let (none, all) = match (c16 != 0, ch) { (false, _) => (v == 0, v == 255), (true, 3) => (v & 128 == 0, v & 128 != 0), (true, _) => (v & 0xF8 == 0, v & 0xF8 == 0xF8) };
            if !all { cmask |= 1 << ch; }
            if !none && !all { partial = true; }
        }
        if rgb24 { cmask &= 7; }
        // Post-processing sprites on small targets leave Z writes on without ever testing that depth.
        let zwrite = d.flags & ZWRITE != 0 && !(spr && d.fbw < 8 && d.ztst == 1);
        let zuse = d.ztst != 1 || zwrite;
        if cmask == 0 && !zwrite { return; }
        if d.ztst == 0 { return; }

        let (fbp, ox, oy) = if zuse { (d.fbp, 0, 0) } else { self.host(d.fbp, d.fbw, c16, bb) };
        let sbb = [bb[0] + ox, bb[1] + oy, bb[2] + ox, bb[3] + oy]; // in the surface
        let target = self.surface(fbp, d.fbw, c16, sbb[3] as u32);
        if !spr && zuse && d.fbw >= 8 { self.promote(target); }
        let mut src = if d.flags & TEX != 0 { Some(self.source(d, target)) } else { None };

        // Range of the source alpha, to drop alpha tests that always or never pass.
        let (vlo, vhi) = (d.amin, d.amax);
        let (alo, ahi) = match &src {
            Some(s) if d.tcc != 0 => {
                let (a, b) = if s.mode == 0 && d.tpsm == 1 && !s.cpu { (0, d.texa & 255) } else { (s.amin, s.amax) };
                match d.tfx { 0 => ((vlo * a >> 7).min(255), (vhi * b >> 7).min(255)), 2 => ((vlo + a).min(255), (vhi + b).min(255)), _ => (a, b) }
            }
            _ => (vlo, vhi),
        };
        let (alo, ahi) = if d.flags & TEX != 0 && !spr { (alo.saturating_sub(1), ahi) } else { (alo, ahi) };
        let ate = d.test & 1 != 0;
        let (atst, aref, afail) = (d.test >> 1 & 7, d.test >> 4 & 255, d.test >> 12 & 3);
        let (mut all, mut none) = (true, false);
        if ate {
            match atst {
                0 => { all = false; none = true; }
                1 => {}
                2 => { all = ahi < aref; none = alo >= aref; }
                3 => { all = ahi <= aref; none = alo > aref; }
                4 => { all = alo == aref && ahi == aref; none = aref < alo || aref > ahi; }
                5 => { all = alo >= aref; none = ahi < aref; }
                6 => { all = alo > aref; none = ahi <= aref; }
                _ => { all = aref < alo || aref > ahi; none = alo == aref && ahi == aref; }
            }
        }
        let date = d.test >> 14 & 1 != 0;
        let datm = d.test >> 15 & 1;
        // (test: 0 none, 1 passing pixels, 2 failing pixels; colour mask; Z write)
        let mut passes: Vec<(u32, u32, bool)> = Vec::with_capacity(4);
        let fail = match afail { 0 => (0, false), 1 => (cmask, false), 2 => (0, zwrite), _ => (cmask & 7, false) };
        if all { passes.push((0, cmask, zwrite)); }
        else if none { passes.push((0, fail.0, fail.1)); }
        else if fail == (cmask, zwrite) { passes.push((0, cmask, zwrite)); }
        else { passes.push((1, cmask, zwrite)); passes.push((2, fail.0, fail.1)); }
        passes.retain(|p| p.1 != 0 || p.2);
        if passes.is_empty() { return; }

        // ---- blending: (output form, blend state, passes over the colour) ----
        let abe = d.flags & ABE != 0;
        let (a, b, mut c, dd) = (d.alpha & 3, d.alpha >> 2 & 3, d.alpha >> 4 & 3, d.alpha >> 6 & 3);
        let mut fix = d.fix;
        if c == 1 && rgb24 { c = 2; fix = 128; }
        if c >= 2 { c = 2; }
        let sel = |v: u32| if v >= 2 { 2 } else { v };
        let (a, b, dd) = (sel(a), sel(b), sel(dd));
        let shader_blend = (abe && (d.flags & PABE != 0 && alo < 128 || d.flags & COLCLAMP == 0)) || partial;
        let mut color_off = false;
        let mut twice = false;
        let (mut bout, mut blend) = (0u32, 0u8);
        if shader_blend { bout = 7; }
        else if abe {
            if a == b || (c == 2 && fix == 0) {
                match dd { 0 => {} 1 => color_off = true, _ => { bout = 2; blend = 0; fix = 0; c = 2; } }
            } else if c == 1 {
                if (a, b, dd) == (0, 2, 1) { bout = 6; blend = 10; twice = true; } else { bout = 7; }
            } else {
                (bout, blend) = match (a, b, dd) {
                    (0, 1, 1) => (8, 1), (0, 2, 1) => (1, 2), (0, 2, 2) => (1, 0), (2, 0, 1) => (1, 3),
                    (1, 2, 2) => (2, 4), (1, 2, 1) => (3, 5), (1, 2, 0) => (0, 6), (0, 1, 2) => (1, 7), (0, 1, 0) => (5, 7),
                    (1, 0, 0) => (4, 6), (1, 0, 2) => (1, 8), (0, 2, 0) => (5, 0), (2, 0, 0) => (4, 0),
                    (2, 1, 1) => (0, 9), (2, 1, 0) => (0, 7), (2, 1, 2) => (0, 9), (2, 0, 2) => (2, 0),
                    _ => (7, 0),
                };
                if (a, b, dd) == (0, 1, 1) && c == 0 && alo >= 128 && ahi == 128 { bout = 0; blend = 0; }
            }
        }
        // Blur chains add up dozens of samples: 8-bit rounding of each blend would show, so blend exactly.
        if spr && d.fbw < 8 && blend == 1 && !twice { bout = 7; blend = 0; }
        if color_off { for p in passes.iter_mut() { p.1 &= 8; } passes.retain(|p| p.1 != 0 || p.2); if passes.is_empty() { return; } }
        let need_dst = bout == 7 || date;

        // ---- target contents ----
        let writes = passes.iter().any(|p| p.1 != 0);
        if writes {
            let over = spr && !abe && !ate && !date && !partial && cmask == 15 && !zuse && {
                let s = unsafe { std::slice::from_raw_parts(d.spr, d.nspr as usize) };
                let area: f32 = s.iter().map(|s| ((s.r[2].abs().min(bb[2] as f32) - s.r[0].max(bb[0] as f32)) * (s.r[3].min(bb[3] as f32) - s.r[1].max(bb[1] as f32))).max(0.0)).sum();
                area >= ((bb[2] - bb[0]) * (bb[3] - bb[1])) as f32
            };
            self.load(target, sbb, over);
        }
        let dst = if need_dst { Some(self.snapshot(target, sbb)) } else { None };
        if let (Some(s), Some(n)) = (&mut src, &dst) {
            // the only snapshot texture was reused for the target copy
            if Rc::ptr_eq(&s.img, n) { let r = [0, 0, self.surfs[target].gw as i32, self.surfs[target].gh as i32]; let keep = self.snapshot(target, r); s.img = keep; }
        }

        // ---- render pass ----
        if zuse { self.surfs[target].used_depth = true; }
        let with_z = zuse || (d.fbw >= 8 && self.surfs[target].used_depth);
        let z = if with_z { self.depth(d.zbp, target) + 1 } else { 0 };
        if self.pass != Some((target, z)) {
            self.end_pass();
            let clear_depth = z > 0 && std::mem::replace(&mut self.depths[z - 1].fresh, false);
            let s = &self.surfs[target];
            self.fr.ops.push(Op::Pass {
                color: match &s.ms { Some((_, v)) => v.clone(), None => s.img.view.clone() }, resolve: None,
                depth: (z > 0).then(|| self.depths[z - 1].view.clone()), clear: false, clear_depth,
            });
            self.pass = Some((target, z));
            self.n_pass += 1;
        }
        if writes {
            let s = &mut self.surfs[target];
            s.ver += 1;
            if s.ms.is_some() { s.ms_dirty = true; }
        }

        // ---- uniforms ----
        let s = &self.surfs[target];
        let samples = if s.ms.is_some() { self.aa } else { 1 };
        let (iw, ih) = (s.img.w, s.img.h);
        let scaled = s.sx != 1.0 || s.sy != 1.0;
        let mut u = U {
            inv: [2.0 / s.gw as f32, 2.0 / s.gh as f32], scale: [s.sx, s.sy], shift: [0.46875; 2],
            atst, aref: aref as f32, fix: fix as f32, bout, fbmsk: m | if rgb24 { 0xFF00_0000 } else { 0 }, datm, ablend: [a, b, c, dd],
            fog: [(d.fogcol & 255) as f32, (d.fogcol >> 8 & 255) as f32, (d.fogcol >> 16 & 255) as f32, 0.0],
            tdim: [1.0; 2], tscale: [1.0; 2], org: [ox as f32, oy as f32, 0.0, 0.0], ta: [0.0, 0.0, 0.0, samples as f32], ..Default::default()
        };
        let mut f = d.tfx << 16;
        let mut set = |on: bool, bit: u32| if on { f |= bit; };
        set(spr, F_SPRITE);
        set(d.flags & FGE != 0, F_FGE);
        set(d.flags & FBA != 0, F_FBA);
        set(date, F_DATE);
        set(rgb24, F_DSTRGB24);
        set(d.flags & COLCLAMP != 0 || !abe, F_COLCLAMP);
        set(d.flags & PABE != 0, F_PABE);
        set(abe, F_ABE);
        set(partial, F_MASK);
        let mut smp = 0;
        if let Some(s) = &src {
            set(true, F_TEX);
            set(d.tcc != 0, F_TCC);
            // Nearest sampling at a higher resolution shows blocks; pictures and movies that the game
            // copies 1:1 look right with linear filtering.
            let mut linear = d.flags & BILINEAR != 0;
            let one_to_one = spr && unsafe { let q = &*d.spr; ((q.uv[2] - q.uv[0]).abs() - (q.r[2] - q.r[0]).abs()).abs() < 0.51 && ((q.uv[3] - q.uv[1]).abs() - (q.r[3] - q.r[1]).abs()).abs() < 0.51 };
            let smooth = !linear && scaled && s.cpu && spr && one_to_one;
            linear |= smooth;
            // Copies between surfaces (scene to display buffer) keep every pixel of the render size.
            let from_surf = spr && scaled && !s.cpu && s.mode % 5 == 0 && d.wms != 3 && d.wmt != 3;
            let copy = from_surf && !linear && one_to_one;
            set(copy, F_COPY);
            set(copy || (from_surf && linear), F_FREE);
            set(linear, F_LINEAR);
            set(!linear, F_BLOCKY);
            // small targets (bloom, blur chains) add up many samples: filter them exactly like the GS
            set(linear && d.fbw >= 8 && s.mode % 5 == 0 && d.wms != 3 && d.wmt != 3, F_HWSAMPLE);
            set(!s.mips || spr, F_LOD0);
            set(d.tpsm == 1 && !s.cpu, F_CT24);
            if s.cpu { if d.wms == 0 { smp |= SMP_REPX; } if d.wmt == 0 { smp |= SMP_REPY; } if s.mips && !spr { smp |= SMP_MIPS; } }
            u.tdim = [1.0 / s.dims[0], 1.0 / s.dims[1]];
            u.tscale = s.scale;
            // smoothed copy: pixel centres of the 1x picture have to hit texel centres
            u.torg = s.org;
            if smooth {
                let q = unsafe { &*d.spr };
                for i in 0..2 {
                    let t = q.uv[i] + (q.r[i].min(q.r[i + 2]).ceil() - q.r[i]) * (q.uv[i + 2] - q.uv[i]) / (q.r[i + 2] - q.r[i]);
                    u.torg[i] += (t + 0.004).floor() + 0.5 - t;
                }
            }
            u.size = [d.tw, d.th];
            u.wrap = [d.wms, d.wmt];
            u.region = [d.minu, d.maxu, d.minv, d.maxv];
            u.src = if s.mode == 5 { 0 } else { s.mode };
            u.page = s.page;
            u.ta = [(d.texa & 255) as f32, (d.texa >> 8 & 255) as f32, (d.texa >> 16 & 1) as f32, samples as f32];
        }

        // ---- geometry ----
        let (first, count, base);
        if spr {
            first = self.fr.spr.len() as u32;
            count = d.nspr;
            base = 0;
            self.fr.spr.extend_from_slice(unsafe { std::slice::from_raw_parts(d.spr, d.nspr as usize) });
        } else {
            first = self.fr.idx.len() as u32;
            count = d.ni;
            base = (self.fr.vtx.len() / 32) as i32;
            unsafe {
                self.fr.idx.extend_from_slice(std::slice::from_raw_parts(d.idx, d.ni as usize));
                self.fr.vtx.extend_from_slice(bytes_of(std::slice::from_raw_parts(d.v, d.nv as usize)));
            }
        }

        // ---- bindings ----
        let img = src.as_ref().map(|s| s.img.clone()).unwrap_or_else(|| self.black.clone());
        let key = uid(&img) ^ (smp as u64) << 56;
        if self.last_bind[1] != key {
            let bg = self.img_bind(&img, smp);
            self.fr.ops.push(Op::Bind(1, bg));
            self.last_bind[1] = key;
        }
        let pal = match &src { Some(s) if (1..=4).contains(&s.mode) => Some(self.palette(d)), _ => None };
        let ph = pal.as_ref().map(|p| p.1).unwrap_or(0);
        if let Some(n) = &dst {
            let pv = pal.as_ref().map(|p| p.0.view.clone()).unwrap_or_else(|| self.black.view.clone());
            let bg = self.aux_group(&pv, &n.view);
            self.fr.ops.push(Op::Bind(2, bg));
            self.last_bind[2] = u64::MAX;
        } else if self.last_bind[2] != ph + 1 || ph == u64::MAX {
            let bg = match (self.aux.get(&ph), &pal) {
                (Some(b), _) => b.clone(),
                (None, Some(p)) => { let b = self.aux_group(&p.0.view, &self.black.view); self.aux.insert(ph, b.clone()); b }
                _ => self.aux0(),
            };
            self.fr.ops.push(Op::Bind(2, bg));
            self.last_bind[2] = ph + 1;
        }
        let s = &self.surfs[target];
        let px = |v: i32, k: f32, lim: u32| ((v.max(0) as f32 * k).round() as u32).min(lim);
        let (x0, y0, x1, y1) = (px(d.sc[0] + ox, s.sx, iw), px(d.sc[1] + oy, s.sy, ih), px(d.sc[2] + ox, s.sx, iw), px(d.sc[3] + oy, s.sy, ih));
        if x0 >= x1 || y0 >= y1 { return; }
        let sc = [x0, y0, x1 - x0, y1 - y0];
        if sc != self.last_sc { self.fr.ops.push(Op::Scissor(sc)); self.last_sc = sc; }

        let cover = samples > 1 && !spr && !date && f & F_HWSAMPLE != 0 && src.as_ref().map_or(false, |s| s.cpu) && (atst == 5 || atst == 6);
        for (test, cm, zw) in passes {
            // Cs * Ad / 128 as twice Cs * Ad / 256
            let rep = if twice && cm & 7 != 0 { 2 } else { 1 };
            for r in 0..rep {
                let last = r + 1 == rep;
                let cm = if last { cm } else { cm & 7 };
                let mut u = u;
                u.flags = f | match test { 1 => F_ATEST, 2 => F_ATFAIL, _ => 0 };
                let k = PipeKey {
                    bout: 0, blend: if cm & 7 == 0 { 0 } else { blend }, mask: cm as u8,
                    zcmp: if zuse { d.ztst as u8 } else { 1 }, zwrite: zw && last, depth: with_z, samples: samples as u8, spr, test: if test != 0 && cover { 2 } else { (test != 0 || date) as u8 },
                };
                if self.last_pipe != Some(k) {
                    if !self.pipes.contains_key(&k) {
                        let p = self.t.pipeline(&self.gpu.device, k);
                        if gpu::cfg_int("hw_pipelog", 0) != 0 {
                            println!("[GS-PIPE] 0 {} {} {} {} {} {} {} {}", k.blend, k.mask, k.zcmp, k.zwrite as u8, k.depth as u8, k.samples, k.spr as u8, k.test);
                        }
                        self.pipes.insert(k, p);
                    }
                    self.fr.ops.push(Op::Pipe(self.pipes[&k].clone()));
                    self.last_pipe = Some(k);
                }
                self.bind_uni(&u);
                self.fr.ops.push(if spr { Op::Spr { first, count } } else { Op::Tri { first, count, base } });
            }
        }
        let _ = PERSP;
    }

    // ------------------------------------------------------------ frame end

    fn flip(&mut self, fbp: u32, fbw: u32, psm: u32, w: u32, h: u32) {
        let c16 = if matches!(psm, 2 | 0xA) { psm } else { 0 };
        let i = self.surface(fbp, fbw, c16, h);
        self.load(i, [0, 0, w as i32, h as i32], false);
        self.resolve(i);
        let s = &self.surfs[i];
        let (sx, sy, gw) = (s.sx, s.sy, s.gw);
        let img = s.img.clone();
        let (pw, ph) = ((w.min(gw) as f32 * sx).round() as u32, (h as f32 * sy).round() as u32);
        if self.ring.first().map_or(true, |r| r.w != pw || r.h != ph) { self.ring = (0..4).map(|_| self.new_img(pw, ph)).collect(); }
        self.ring_i = (self.ring_i + 1) % self.ring.len();
        let r = self.ring[self.ring_i].clone();
        self.end_pass();
        self.fr.ops.push(Op::Copy { src: img.tex.clone(), dst: r.tex.clone(), r: [0, 0, pw, ph] });
        self.fr.ops.push(Op::Shown(Shown { tex: r.tex.clone(), view: r.view.clone() }));
        self.stats = format!("draws={} passes={} readbacks={} new_tex={} tex_mb={} surfaces={} pipes={} enc_ms={:.2} gpu_ms={:.2}",
            self.n_draw, self.n_pass, self.n_read, self.n_tex, self.tex_bytes >> 20, self.surfs.len(), self.pipes.len(),
            ENC_US.load(Relaxed) as f64 / 1000.0, GPU_US.load(Relaxed) as f64 / 1000.0);
        self.n_draw = 0; self.n_pass = 0; self.n_read = 0; self.n_tex = 0;
        self.send();
        self.frame += 1;
        self.evict();
        // Follow the window size once it has been stable for a few frames.
        let want = self.wanted();
        if want != (self.out_w, self.out_h) {
            self.pend = if (self.pend.0, self.pend.1) == want { (want.0, want.1, self.pend.2 + 1) } else { (want.0, want.1, 0) };
            if self.pend.2 >= 4 {
                self.out_w = want.0; self.out_h = want.1;
                for k in 0..self.surfs.len() { if self.surfs[k].fbw >= 8 { let gh = self.surfs[k].gh; self.regrow(k, gh); } }
                self.depths.clear();
                self.snap = None;
            }
        }
    }
}

fn halve(l: &(u32, u32, Vec<u32>)) -> (u32, u32, Vec<u32>) {
    let (w, h) = ((l.0 / 2).max(1), (l.1 / 2).max(1));
    let mut o = Vec::with_capacity((w * h) as usize);
    for y in 0..h as usize {
        let a = &l.2[y * 2 * l.0 as usize..][..l.0 as usize];
        let b = &l.2[(y * 2 + 1) * l.0 as usize..][..l.0 as usize];
        for x in 0..w as usize {
            let p = [a[x * 2], a[x * 2 + 1], b[x * 2], b[x * 2 + 1]];
            let e: u32 = p.iter().map(|v| v & 0x00FF_00FF).sum::<u32>() + 0x0002_0002;
            let f: u32 = p.iter().map(|v| v >> 8 & 0x00FF_00FF).sum::<u32>() + 0x0002_0002;
            o.push((e >> 2 & 0x00FF_00FF) | (f >> 2 & 0x00FF_00FF) << 8);
        }
    }
    (w, h, o)
}

// ---------------------------------------------------------------- C interface (gs/gs_hw.h)

fn with<R>(f: impl FnOnce(&mut Hw) -> R) -> Option<R> { HW.lock().unwrap_or_else(|e| e.into_inner()).as_mut().map(|h| f(h)) }

#[no_mangle]
pub extern "C" fn moh_hw_ready() -> i32 { gpu::get().map_or(0, |g| g.gs_capable as i32) }

#[no_mangle]
pub extern "C" fn moh_hw_init_offscreen() -> i32 {
    if gpu::get().is_none() { if let Err(e) = gpu::create(None) { println!("[RENDER] {e}"); } }
    moh_hw_ready()
}

#[no_mangle]
pub extern "C" fn moh_hw_reset(vram: *const u8) {
    let Some(g) = gpu::get() else { return };
    let mut h = HW.lock().unwrap_or_else(|e| e.into_inner());
    if h.is_none() { *h = Some(Box::new(Hw::new(g))); }
    let h = h.as_mut().unwrap();
    h.vram = vram;
    h.own_m = [0; 512];
    h.gen += 1;
    let gen = h.gen;
    h.gens.fill(gen);
    h.page_gens = [gen; 512];
    h.own_ver += 1;
}

#[no_mangle]
pub extern "C" fn moh_hw_draw(d: *const GsHwDraw) { with(|h| h.draw(unsafe { &*d })); }

#[no_mangle]
pub extern "C" fn moh_hw_cpu_wrote(bp: u32, bw: u32, psm: u32, x: i32, y: i32, w: i32, h: i32) { with(|k| k.cpu_wrote(bp, bw, psm, x, y, w, h)); }

#[no_mangle]
pub extern "C" fn moh_hw_gpu_owned(bp: u32, bw: u32, psm: u32, x: i32, y: i32, w: i32, h: i32) -> i32 { with(|k| k.gpu_owned(bp, bw, psm, x, y, w, h)).unwrap_or(false) as i32 }

#[no_mangle]
pub extern "C" fn moh_hw_read_back(bp: u32, bw: u32, psm: u32, x: i32, y: i32, w: i32, h: i32) { with(|k| k.read_back(bp, bw, psm, x, y, w, h)); }

#[no_mangle]
pub extern "C" fn moh_hw_flip(fbp: u32, fbw: u32, psm: u32, w: u32, h: u32) { with(|k| k.flip(fbp, fbw, psm, w, h)); }

#[no_mangle]
pub extern "C" fn moh_hw_finish() {
    let rx = with(|h| { let (tx, rx) = std::sync::mpsc::channel(); h.end_pass(); h.fr.ops.push(Op::Sync(tx)); h.send(); rx });
    if let Some(rx) = rx { let _ = rx.recv(); }
}

#[no_mangle]
pub extern "C" fn moh_hw_stats(buf: *mut u8, cap: u32) {
    let s = with(|h| h.stats.clone()).unwrap_or_default();
    if cap == 0 || buf.is_null() { return; }
    let n = s.len().min(cap as usize - 1);
    unsafe { std::ptr::copy_nonoverlapping(s.as_ptr(), buf, n); *buf.add(n) = 0; }
}

#[no_mangle]
pub extern "C" fn moh_hw_capture(out: *mut u32, cap_px: u32, w: *mut u32, h: *mut u32, scaled: i32) -> i32 {
    let (Some(g), Some(s)) = (gpu::get(), SHOWN.lock().unwrap().clone()) else { return 0 };
    let (sw, sh) = (s.tex.width(), s.tex.height());
    let mut enc = g.device.create_command_encoder(&Default::default());
    let b = read_cmd(&g.device, &mut enc, &s.tex, [0, 0, sw, sh]);
    g.queue.submit(std::iter::once(enc.finish()));
    let px = read_finish(&g.device, b, [0, 0, sw, sh]);
    let (ow, oh) = if scaled != 0 { (sw, sh) } else { (640, 448) };
    if ow * oh > cap_px { return 0; }
    let o = unsafe { std::slice::from_raw_parts_mut(out, (ow * oh) as usize) };
    if (ow, oh) == (sw, sh) { o.copy_from_slice(&px); }
    else {
        // box filter down to the GS size
        for y in 0..oh { for x in 0..ow {
            let (x0, x1) = (x * sw / ow, ((x + 1) * sw / ow).max(x * sw / ow + 1));
            let (y0, y1) = (y * sh / oh, ((y + 1) * sh / oh).max(y * sh / oh + 1));
            let (mut c, mut n) = ([0u32; 4], 0);
            for j in y0..y1 { for i in x0..x1 { let p = px[(j * sw + i) as usize]; for k in 0..4 { c[k] += p >> (8 * k) & 255; } n += 1; } }
            o[(y * ow + x) as usize] = (0..4).fold(0, |a, k| a | ((c[k] + n / 2) / n) << (8 * k));
        } }
    }
    unsafe { if !w.is_null() { *w = ow; } if !h.is_null() { *h = oh; } }
    1
}
