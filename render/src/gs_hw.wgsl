// Hardware GS renderer shader. Colours are handled in the GS range 0..255 (alpha 128 = 1.0) and
// truncated where the GS truncates, so that 1x output matches gs/gs.c closely.

struct U {
    inv: vec2<f32>,       // 2 / target size in GS pixels
    scale: vec2<f32>,     // target pixels per GS pixel
    tdim: vec2<f32>,      // 1 / texture size in texels (GS pixels for surfaces)
    tscale: vec2<f32>,    // texture pixels per texel
    torg: vec2<f32>,      // texel offset of the texture inside the surface
    shift: vec2<f32>,     // sampling point shift in target pixels
    size: vec2<i32>,      // TW, TH
    wrap: vec2<u32>,      // WMS, WMT
    region: vec4<i32>,    // MINU, MAXU, MINV, MAXV
    flags: u32,
    atst: u32,
    aref: f32,
    src: u32,             // texel source, see texel()
    fog: vec4<f32>,
    ablend: vec4<u32>,    // A B C D
    fix: f32,
    bout: u32,            // blend output form, see blend_out()
    fbmsk: u32,
    datm: u32,
    ta: vec4<f32>,        // TA0, TA1, AEM, MSAA samples
    page: vec4<i32>,      // PSMT8 on a 32-bit surface: page offset, texture bw, surface bw
    org: vec4<f32>,       // xy: position of the target inside its surface, GS pixels
};

const F_TEX: u32 = 1u;
const F_FGE: u32 = 2u;
const F_FBA: u32 = 4u;
const F_LINEAR: u32 = 8u;
const F_SPRITE: u32 = 16u;
const F_TCC: u32 = 32u;
const F_HWSAMPLE: u32 = 64u;
const F_CT24: u32 = 128u;
const F_ATEST: u32 = 256u;    // discard pixels that fail the alpha test
const F_ATFAIL: u32 = 512u;   // discard pixels that pass it
const F_DATE: u32 = 1024u;
const F_DSTRGB24: u32 = 2048u; // Ad reads as 128
const F_COLCLAMP: u32 = 4096u;
const F_PABE: u32 = 8192u;
const F_ABE: u32 = 16384u;
const F_MASK: u32 = 32768u;    // partial FBMSK
const F_TFX: u32 = 16u;        // TFX in bits 16..17
const F_LOD0: u32 = 262144u;
const F_BLOCKY: u32 = 524288u; // nearest sampling
const F_COPY: u32 = 1048576u;  // 1:1 sprite from a surface of the same scale: copy its pixels
const F_FREE: u32 = 2097152u;  // sprite from a surface: no clamping at the sprite edges

@group(0) @binding(0) var<uniform> u: U;
@group(1) @binding(0) var tex: texture_2d<f32>;
@group(1) @binding(1) var smp: sampler;
@group(2) @binding(0) var pal: texture_2d<f32>;
@group(2) @binding(1) var dst: texture_2d<f32>;
@group(2) @binding(2) var lut: texture_2d<u32>;

struct V {
    @builtin(position) pos: vec4<f32>,
    @location(0) @interpolate(linear, centroid) col: vec4<f32>,
    @location(1) @interpolate(linear) stq: vec4<f32>,
    @location(2) @interpolate(flat) spr: vec4<f32>,   // x0 y0 u0 v0
    @location(3) @interpolate(flat) sprd: vec4<f32>,  // du dv, first pixel x y
    @location(4) @interpolate(flat) spre: vec2<f32>,  // last pixel x y
};

fn place(p: vec2<f32>, z: f32) -> vec4<f32> {
    let q = p + u.org.xy + u.shift / u.scale;
    return vec4<f32>(q.x * u.inv.x - 1.0, 1.0 - q.y * u.inv.y, z, 1.0);
}

@vertex
fn vs_tri(@location(0) xyz: vec3<f32>, @location(1) rgba: vec4<f32>, @location(2) stq: vec3<f32>, @location(3) fog: u32) -> V {
    var o: V;
    // The game clips the scene at the picture border: vertices there must not follow the sampling
    // shift, or some MSAA samples of the first row and column of pixels stay uncovered.
    let edge = xyz.xy < vec2<f32>(0.1) & u.scale > vec2<f32>(1.0);
    o.pos = place(xyz.xy - select(vec2<f32>(0.0), u.shift / u.scale, edge), xyz.z);
    o.col = rgba * 255.0;
    o.stq = vec4<f32>(stq, f32(fog));
    return o;
}

@vertex
fn vs_spr(@builtin(vertex_index) vi: u32, @location(0) r: vec4<f32>, @location(1) uv: vec4<f32>,
          @location(2) z: f32, @location(3) rgba: vec4<f32>, @location(4) fog: u32) -> V {
    var o: V;
    let cx = array<f32, 6>(0.0, 1.0, 0.0, 0.0, 1.0, 1.0);
    let cy = array<f32, 6>(0.0, 0.0, 1.0, 1.0, 0.0, 1.0);
    let c = vec2<f32>(cx[vi], cy[vi]);
    // Same for a sprite that starts at the border of the target.
    let p = mix(r.xy, r.zw, c);
    o.pos = place(select(p, vec2<f32>(-1.0), p <= vec2<f32>(0.0)), z);
    o.col = rgba * 255.0;
    o.stq = vec4<f32>(0.0, 0.0, 1.0, f32(fog));
    let d = (uv.zw - uv.xy) / (r.zw - r.xy);
    let lo = ceil(min(r.xy, r.zw));
    o.spr = vec4<f32>(r.xy, uv.xy);
    o.sprd = vec4<f32>(d, lo);
    o.spre = max(ceil(max(r.xy, r.zw)) - 1.0, lo);
    return o;
}

fn wrap1(c: i32, mode: u32, size: i32, mn: i32, mx: i32) -> i32 {
    switch mode {
        case 0u: { return c & (size - 1); }
        case 1u: { return clamp(c, 0, size - 1); }
        case 2u: { return min(max(c, mn), mx); }
        default: { return (c & mn) | mx; }
    }
}

fn surf_load(p: vec2<i32>) -> vec4<f32> {
    let q = vec2<i32>((vec2<f32>(p) + 0.5) * u.tscale);
    return round(textureLoad(tex, q, 0) * 255.0);
}

fn ct24(c: vec4<f32>) -> vec4<f32> {
    if ((u.flags & F_CT24) == 0u) { return c; }
    let zero = u.ta.z != 0.0 && c.r + c.g + c.b == 0.0;
    return vec4<f32>(c.rgb, select(u.ta.x, 0.0, zero));
}

fn texel(c: vec2<i32>) -> vec4<f32> {
    let x = wrap1(c.x, u.wrap.x, u.size.x, u.region.x, u.region.y);
    let y = wrap1(c.y, u.wrap.y, u.size.y, u.region.z, u.region.w);
    var i = 0u;
    if (u.src == 0u) {
        return ct24(surf_load(vec2<i32>(x, y) + vec2<i32>(u.torg)));
    } else if (u.src == 4u) {
        // PSMT8 view of a 32-bit surface
        let pg = (y >> 6u) * u.page.y + (x >> 7u) + u.page.x;
        let l = textureLoad(lut, vec2<i32>(x & 127, y & 63), 0);
        let p = vec2<i32>((pg % u.page.z) * 64, (pg / u.page.z) * 32) + vec2<i32>(l.xy);
        i = u32(surf_load(p)[l.z]);
    } else {
        i = u32(surf_load(vec2<i32>(x, y) + vec2<i32>(u.torg)).a);
        if (u.src == 2u) { i = i & 15u; } else if (u.src == 3u) { i = i >> 4u; }
    }
    return round(textureLoad(pal, vec2<i32>(i32(i), 0), 0) * 255.0);
}

fn sample(uv: vec2<f32>, dx: vec2<f32>, dy: vec2<f32>) -> vec4<f32> {
    if ((u.flags & F_COPY) != 0u) { return ct24(round(textureLoad(tex, vec2<i32>((uv + u.torg) * u.tscale), 0) * 255.0)); }
    if ((u.flags & F_LINEAR) == 0u) { return texel(vec2<i32>(floor(uv))); }
    if ((u.flags & F_HWSAMPLE) != 0u) {
        var t = uv;
        if (u.wrap.x == 2u) { t.x = clamp(t.x, f32(u.region.x) + 0.5, f32(u.region.y) + 0.5); }
        else if (u.wrap.x == 1u) { t.x = clamp(t.x, 0.5, f32(u.size.x) - 0.5); }
        if (u.wrap.y == 2u) { t.y = clamp(t.y, f32(u.region.z) + 0.5, f32(u.region.w) + 0.5); }
        else if (u.wrap.y == 1u) { t.y = clamp(t.y, 0.5, f32(u.size.y) - 0.5); }
        t = (t + u.torg) * u.tdim;
        if ((u.flags & F_LOD0) != 0u) { return ct24(textureSampleLevel(tex, smp, t, 0.0) * 255.0); }
        return ct24(textureSampleGrad(tex, smp, t, dx * u.tdim, dy * u.tdim) * 255.0);
    }
    let c = uv - 0.5;
    let b = floor(c);
    let f = floor((c - b) * 16.0) / 16.0; // the GS has 4 bits of weight
    let i = vec2<i32>(b);
    return mix(mix(texel(i), texel(i + vec2<i32>(1, 0)), f.x),
               mix(texel(i + vec2<i32>(0, 1)), texel(i + vec2<i32>(1, 1)), f.x), f.y);
}

struct O {
    @location(0) c: vec4<f32>,
    @location(0) @second_blend_source f: vec4<f32>,
};

fn alpha_pass(a: f32) -> bool {
    switch u.atst {
        case 0u: { return false; }
        case 1u: { return true; }
        case 2u: { return a < u.aref; }
        case 3u: { return a <= u.aref; }
        case 4u: { return a == u.aref; }
        case 5u: { return a >= u.aref; }
        case 6u: { return a > u.aref; }
        default: { return a != u.aref; }
    }
}

fn pick(sel: u32, cs: vec3<f32>, cd: vec3<f32>) -> vec3<f32> {
    switch sel { case 0u: { return cs; } case 1u: { return cd; } default: { return vec3<f32>(0.0); } }
}

const E: f32 = 0.004;

fn shade(v: V) -> vec4<f32> {
    var stq = v.stq;
    let frag = v.pos.xy / u.scale - u.org.xy;
    var uv = stq.xy / stq.z;
    let dx = dpdx(uv);
    let dy = dpdy(uv);
    if ((u.flags & F_SPRITE) != 0u) {
        var g = frag - 0.5;
        if ((u.flags & F_FREE) != 0u) {}
        else if ((u.flags & F_BLOCKY) == 0u) { g = clamp(frag - 0.5, v.sprd.zw, v.spre); }
        else { g = clamp(floor(frag + E), v.sprd.zw, v.spre); }
        uv = v.spr.zw + (g - v.spr.xy) * v.sprd.xy;
        if ((u.flags & F_COPY) != 0u) {
            let base = floor(v.spr.zw + (v.sprd.zw - v.spr.xy) * v.sprd.xy + E);
            let o = frag - v.sprd.zw;
            uv = select(base + o, base + 1.0 - o, v.sprd.xy < vec2<f32>(0.0));
        }
    }
    var c = floor(clamp(v.col, vec4<f32>(0.0), vec4<f32>(255.0)) + E);
    if ((u.flags & F_TEX) != 0u) {
        let t = floor(sample(uv, dx, dy) + E);
        let tcc = (u.flags & F_TCC) != 0u;
        let a = c.a;
        switch (u.flags >> F_TFX) & 3u {
            case 0u: {
                c = vec4<f32>(min(floor(c.rgb * t.rgb / 128.0 + E), vec3<f32>(255.0)), a);
                if (tcc) { c.a = min(floor(a * t.a / 128.0 + E), 255.0); }
            }
            case 1u: { c = vec4<f32>(t.rgb, select(a, t.a, tcc)); }
            case 2u: {
                c = vec4<f32>(min(floor(c.rgb * t.rgb / 128.0 + E) + a, vec3<f32>(255.0)), a);
                if (tcc) { c.a = min(a + t.a, 255.0); }
            }
            default: { c = vec4<f32>(min(floor(c.rgb * t.rgb / 128.0 + E) + a, vec3<f32>(255.0)), select(a, t.a, tcc)); }
        }
    }
    if ((u.flags & F_FGE) != 0u) {
        let f = floor(stq.w + E);
        c = vec4<f32>(floor((c.rgb * f + u.fog.rgb * (255.0 - f)) / 256.0 + E), c.a);
    }
    return c;
}

fn blend_out(v: V, cs: vec4<f32>) -> O {
    var o: O;
    var a_out = cs.a;
    if ((u.flags & F_FBA) != 0u && a_out < 128.0) { a_out += 128.0; }
    var f = u.fix / 128.0;
    if (u.ablend.z == 0u) { f = cs.a / 128.0; }
    var c = cs.rgb;
    switch u.bout {
        case 0u: {}
        case 1u: { c = floor(c * f + E); }
        case 2u: { c = vec3<f32>(max(f - 1.0, 0.0) * 255.0); }
        case 3u: { c = vec3<f32>(f * 255.0); }
        case 4u: { c = max(c * (1.0 - f), vec3<f32>(0.0)); }
        case 5u: { c = c * (1.0 + f); }
        // The GS truncates the finished sum, the GPU rounds source and sum. Truncating the source darkens
        // stacks of fog layers by 2 of 255, rounding it brightens them as much: go halfway.
        case 8u: { c = floor(c * f + 0.25); }
        case 6u: { c = min(c * 255.0 / 256.0, vec3<f32>(255.0)); }
        default: {
            // everything the fixed function cannot express: blend with a copy of the target
            let d = round(textureLoad(dst, vec2<i32>(v.pos.xy), 0) * 255.0);
            let ad = select(d.a, 128.0, (u.flags & F_DSTRGB24) != 0u);
            if (u.ablend.z == 1u) { f = ad / 128.0; }
            if ((u.flags & F_ABE) != 0u && !((u.flags & F_PABE) != 0u && cs.a < 128.0)) {
                c = floor((pick(u.ablend.x, cs.rgb, d.rgb) - pick(u.ablend.y, cs.rgb, d.rgb)) * f + E) + pick(u.ablend.w, cs.rgb, d.rgb);
            }
            if ((u.flags & F_COLCLAMP) != 0u) { c = clamp(c, vec3<f32>(0.0), vec3<f32>(255.0)); }
            else { c = vec3<f32>(vec3<i32>(c) & vec3<i32>(255)); }
            if ((u.flags & F_MASK) != 0u) {
                let m = u.fbmsk;
                let mv = vec4<u32>(m & 255u, (m >> 8u) & 255u, (m >> 16u) & 255u, m >> 24u);
                let n = (vec4<u32>(vec4<f32>(c, a_out)) & (vec4<u32>(255u) ^ mv)) | (vec4<u32>(d) & mv);
                c = vec3<f32>(n.rgb);
                a_out = f32(n.a);
            }
        }
    }
    o.c = vec4<f32>(c, a_out) / 255.0;
    o.f = vec4<f32>(f);
    return o;
}

fn tested(v: V, c: vec4<f32>) -> bool {
    if ((u.flags & (F_ATEST | F_ATFAIL)) != 0u) {
        if (alpha_pass(c.a) == ((u.flags & F_ATFAIL) != 0u)) { return false; }
    }
    if ((u.flags & F_DATE) != 0u) {
        let d = round(textureLoad(dst, vec2<i32>(v.pos.xy), 0).a * 255.0);
        if ((d >= 128.0) != (u.datm != 0u)) { return false; }
    }
    return true;
}

// Entry points: with the second blend source or not (a pipeline must match), with discard or not
// (discard turns early depth tests off).
@fragment
fn fs_plain(v: V) -> @location(0) vec4<f32> { return blend_out(v, shade(v)).c; }

@fragment
fn fs_plain2(v: V) -> O { return blend_out(v, shade(v)); }

@fragment
fn fs_test(v: V) -> @location(0) vec4<f32> {
    let c = shade(v);
    if (!tested(v, c)) { discard; }
    return blend_out(v, c).c;
}

@fragment
fn fs_test2(v: V) -> O {
    let c = shade(v);
    if (!tested(v, c)) { discard; }
    return blend_out(v, c);
}

// Alpha test with MSAA: cover as many samples as the edge covers of the pixel, so that leaves and
// fences get smooth edges. The pass for failing pixels takes the other samples.
fn coverage(a: f32) -> u32 {
    let n = u.ta.w;
    let edge = u.aref + select(0.0, 1.0, u.atst == 6u) - 0.5;
    let k = u32(round(clamp((a - edge) / max(fwidth(a), 1.0) + 0.5, 0.0, 1.0) * n));
    let m = (1u << k) - 1u;
    return select(m, ((1u << u32(n)) - 1u) ^ m, (u.flags & F_ATFAIL) != 0u);
}

struct C1 { @location(0) c: vec4<f32>, @builtin(sample_mask) m: u32 };
struct C2 {
    @location(0) c: vec4<f32>,
    @location(0) @second_blend_source f: vec4<f32>,
    @builtin(sample_mask) m: u32,
};

@fragment
fn fs_cover(v: V) -> C1 {
    let c = shade(v);
    var o: C1;
    o.m = coverage(c.a);
    o.c = blend_out(v, c).c;
    return o;
}

@fragment
fn fs_cover2(v: V) -> C2 {
    let c = shade(v);
    let b = blend_out(v, c);
    var o: C2;
    o.m = coverage(c.a);
    o.c = b.c;
    o.f = b.f;
    return o;
}

// ---- copies between surfaces: rectangles in target pixels, texture coordinates normalised ----
struct B { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };

@vertex
fn vs_blit(@builtin(vertex_index) vi: u32, @location(0) r: vec4<f32>, @location(1) uv: vec4<f32>) -> B {
    let cx = array<f32, 6>(0.0, 1.0, 0.0, 0.0, 1.0, 1.0);
    let cy = array<f32, 6>(0.0, 0.0, 1.0, 1.0, 0.0, 1.0);
    let c = vec2<f32>(cx[vi], cy[vi]);
    let p = mix(r.xy, r.zw, c);
    var o: B;
    o.pos = vec4<f32>(p.x * u.inv.x - 1.0, 1.0 - p.y * u.inv.y, 0.0, 1.0);
    o.uv = mix(uv.xy, uv.zw, c);
    return o;
}

@fragment
fn fs_blit(v: B) -> @location(0) vec4<f32> {
    return textureLoad(tex, vec2<i32>(v.uv * vec2<f32>(textureDimensions(tex))), 0);
}

// Box filter over the source pixels of one target pixel (tscale = source pixels per target pixel).
@fragment
fn fs_box(v: B) -> @location(0) vec4<f32> {
    let d = vec2<f32>(textureDimensions(tex));
    let n = max(ceil(u.tscale - 0.01), vec2<f32>(1.0));
    let c = v.uv * d;
    var s = vec4<f32>(0.0);
    for (var y = 0.0; y < n.y; y += 1.0) {
        for (var x = 0.0; x < n.x; x += 1.0) {
            let p = c + ((vec2<f32>(x, y) + 0.5) / n - 0.5) * u.tscale;
            s += textureSampleLevel(tex, smp, p / d, 0.0);
        }
    }
    return s / (n.x * n.y);
}
