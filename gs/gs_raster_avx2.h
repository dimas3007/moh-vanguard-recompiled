/* AVX2 versions of the triangle and sprite loops of gs.c (included by it), eight pixels at a time.
 *
 * Every result is bit-identical to the scalar loops, which stay as the reference and handle the
 * states not covered here (16-bit frame or Z buffers, dithering) and CPUs without AVX2:
 *  - the same float/double operations in the same order run in every lane under the same MXCSR
 *    rounding mode (no FMA: only "avx2" is enabled); edge functions are kept in doubles, where all
 *    values are exact integers;
 *  - texture coordinates outside +-2^30 or NaN go through the scalar sampler.
 * Pixels are handled in groups aligned to x = 8n. In the 32-bit layouts such a group is the even or
 * the odd qwords of one 64-byte line (GsLine8). A group never leaves its row or its page, so the
 * row ownership of the worker threads and the page hazard tracking hold for the unmodified pixels
 * that are written back with it. */
#include <immintrin.h>
#define GS_AVX  __attribute__((target("avx2")))
#define GS_AVXI static inline __attribute__((always_inline, target("avx2")))

typedef struct { uint8_t *p; int odd; } GsLine8;

GS_AVXI GsLine8 gs8_line(uint32_t row, const uint32_t *xt, int32_t x8) {
    uint32_t a = (row + xt[x8]) & (GS_VRAM_SIZE - 1u);
    GsLine8 l = { g_vram + (a & ~63u), (int)((a >> 3) & 1u) };
    return l;
}
GS_AVXI __m256i gs8_load(GsLine8 l) {
    const uint8_t *p = l.p + l.odd * 8;
    __m128d lo = _mm_loadh_pd(_mm_load_sd((const double *)p), (const double *)(p + 16));
    __m128d hi = _mm_loadh_pd(_mm_load_sd((const double *)(p + 32)), (const double *)(p + 48));
    return _mm256_set_m128i(_mm_castpd_si128(hi), _mm_castpd_si128(lo));
}
GS_AVXI void gs8_store(GsLine8 l, __m256i v) {
    uint8_t *p = l.p + l.odd * 8;
    __m128i lo = _mm256_castsi256_si128(v), hi = _mm256_extracti128_si256(v, 1);
    _mm_storel_epi64((__m128i *)p, lo);
    _mm_storeh_pd((double *)(p + 16), _mm_castsi128_pd(lo));
    _mm_storel_epi64((__m128i *)(p + 32), hi);
    _mm_storeh_pd((double *)(p + 48), _mm_castsi128_pd(hi));
}

GS_AVXI __m256i gs8_set1(uint32_t v) { return _mm256_set1_epi32((int)v); }
GS_AVXI __m256i gs8_gather(const void *base, __m256i idx, const int scale) {
    return scale == 4 ? _mm256_i32gather_epi32((const int *)base, idx, 4) : _mm256_i32gather_epi32((const int *)base, idx, 1);
}

/* Bits of b where m is set, of a elsewhere (FBMSK is a bit mask) */
GS_AVXI __m256i gs8_bitsel(__m256i a, __m256i b, __m256i m) {
    return _mm256_xor_si256(a, _mm256_and_si256(_mm256_xor_si256(a, b), m));
}

/* gs_floor_i */
GS_AVXI __m256i gs8_floor_i(__m256 f) {
    __m256i i = _mm256_cvttps_epi32(f);
    return _mm256_add_epi32(i, _mm256_castps_si256(_mm256_cmp_ps(f, _mm256_cvtepi32_ps(i), _CMP_LT_OQ)));
}
/* gs_wrap */
GS_AVXI __m256i gs8_wrap(__m256i c, uint32_t mode, int32_t size, int32_t mn, int32_t mx) {
    switch (mode) {
        case 0:  return _mm256_and_si256(c, _mm256_set1_epi32(size - 1));
        case 1:  return _mm256_min_epi32(_mm256_max_epi32(c, _mm256_setzero_si256()), _mm256_set1_epi32(size - 1));
        case 2: { /* c < mn ? mn : (c > mx ? mx : c), also for mn > mx */
            __m256i n = _mm256_set1_epi32(mn);
            return _mm256_blendv_epi8(_mm256_min_epi32(c, _mm256_set1_epi32(mx)), n, _mm256_cmpgt_epi32(n, c));
        }
        default: return _mm256_or_si256(_mm256_and_si256(c, _mm256_set1_epi32(mn)), _mm256_set1_epi32(mx));
    }
}

/* Row part of the texel address and the x bit it flips (PSMT8/PSMT4). */
GS_AVXI void gs8_tex_row(const GsDraw *d, const GsLayout *L, __m256i v, __m256i *row, __m256i *flip) {
    __m256i pg = _mm256_mullo_epi32(_mm256_srl_epi32(v, _mm_cvtsi32_si128((int)L->phs)), gs8_set1(d->tbwe * L->pagesz));
    __m256i y = gs8_gather(L->ytn, _mm256_and_si256(v, gs8_set1(L->phm)), 4);
    *row = _mm256_add_epi32(_mm256_add_epi32(pg, y), gs8_set1(d->tbase));
    __m256i s = _mm256_xor_si256(_mm256_slli_epi32(v, 4), _mm256_slli_epi32(v, 3)); /* bit 5 = bit 1 ^ bit 2 */
    if (L->flip == 0x40u) s = _mm256_slli_epi32(s, 1);
    *flip = _mm256_and_si256(s, gs8_set1(L->flip));
}

/* gs_tex_fetch at address row + (xpart ^ flip) */
GS_AVXI __m256i gs8_fetch(const GsDraw *d, const GsLayout *L, const int TK, __m256i row, __m256i flip, __m256i xpart) {
    __m256i a = _mm256_and_si256(_mm256_add_epi32(row, _mm256_xor_si256(xpart, flip)), gs8_set1(L->mask));
    __m256i g, i;
    if (TK == TK_CT32) return gs8_gather(g_vram, a, 1);
    if (TK == TK_T8) {
        i = _mm256_and_si256(gs8_gather(g_vram, a, 1), gs8_set1(0xFFu));
        return gs8_gather(d->pal, i, 4);
    }
    if (TK == TK_T4) {
        g = gs8_gather(g_vram, _mm256_srli_epi32(a, 1), 1);
        i = _mm256_srlv_epi32(g, _mm256_slli_epi32(_mm256_and_si256(a, gs8_set1(1u)), 2));
        return gs8_gather(d->pal, _mm256_and_si256(i, gs8_set1(15u)), 4);
    }
    g = gs8_gather(g_vram, a, 1);
    __m256i zero = _mm256_setzero_si256();
    switch (d->tpsm) {
        case 0x01: case 0x31: {
            __m256i px = _mm256_and_si256(g, gs8_set1(0x00FFFFFFu)), al = gs8_set1(d->ta0 << 24);
            if (d->aem) al = _mm256_andnot_si256(_mm256_cmpeq_epi32(px, zero), al);
            return _mm256_or_si256(px, al);
        }
        case 0x02: case 0x0A: case 0x32: case 0x3A: {
            __m256i r = _mm256_and_si256(_mm256_slli_epi32(g, 3), gs8_set1(0xF8u));
            __m256i gr = _mm256_and_si256(_mm256_slli_epi32(g, 6), gs8_set1(0xF800u));
            __m256i b = _mm256_and_si256(_mm256_slli_epi32(g, 9), gs8_set1(0xF80000u));
            __m256i rgb = _mm256_or_si256(_mm256_or_si256(r, gr), b);
            __m256i a0 = gs8_set1(d->ta0 << 24);
            if (d->aem) a0 = _mm256_andnot_si256(_mm256_cmpeq_epi32(rgb, zero), a0);
            __m256i hi = _mm256_srai_epi32(_mm256_slli_epi32(g, 16), 31);
            return _mm256_or_si256(rgb, _mm256_blendv_epi8(a0, gs8_set1(d->ta1 << 24), hi));
        }
        case 0x1B: return gs8_gather(d->pal, _mm256_srli_epi32(g, 24), 4);
        case 0x24: return gs8_gather(d->pal, _mm256_and_si256(_mm256_srli_epi32(g, 24), gs8_set1(15u)), 4);
        case 0x2C: return gs8_gather(d->pal, _mm256_srli_epi32(g, 28), 4);
        default:   return g; /* 0x00, 0x30 */
    }
}

/* Two channels per lane: (c0 * (16 - w) + c1 * w), the sum fits 16 bits per channel */
GS_AVXI __m256i gs8_lerp(__m256i c0, __m256i c1, __m256i w0, __m256i w1) {
    return _mm256_add_epi16(_mm256_mullo_epi16(c0, w0), _mm256_mullo_epi16(c1, w1));
}

/* gs_tex_sample for the lanes set in m */
GS_AVXI __m256i gs8_sample(const GsDraw *d, GsWStat *ws, const int TK, const int BIL, __m256i m, __m256 u, __m256 v) {
    const GsLayout *L = &g_lay[d->tlay_id];
    const uint32_t *xt = g_txt[d->tlay_id][0];
    const __m256 absm = _mm256_castsi256_ps(gs8_set1(0x7FFFFFFFu)), lim = _mm256_set1_ps(1073741824.0f);
    __m256 ok = _mm256_and_ps(_mm256_cmp_ps(_mm256_and_ps(u, absm), lim, _CMP_LT_OQ),
                              _mm256_cmp_ps(_mm256_and_ps(v, absm), lim, _CMP_LT_OQ));
    unsigned mm = (unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(m));
    if (__builtin_expect((mm & ~(unsigned)_mm256_movemask_ps(ok)) != 0u, 0)) {
        _Alignas(32) float fu[8], fv[8];
        _Alignas(32) uint32_t out[8];
        _mm256_store_ps(fu, u); _mm256_store_ps(fv, v);
        for (int i = 0; i < 8; i++) out[i] = (mm >> i & 1u) ? gs_tex_sample(d, ws, fu[i], fv[i]) : 0u;
        return _mm256_load_si256((const __m256i *)out);
    }
    if (!BIL) {
        __m256i ui = gs8_wrap(gs8_floor_i(u), d->wms, d->tw, d->minu, d->maxu);
        __m256i vi = gs8_wrap(gs8_floor_i(v), d->wmt, d->th, d->minv, d->maxv);
        __m256i row, flip;
        gs8_tex_row(d, L, vi, &row, &flip);
        return gs8_fetch(d, L, TK, row, flip, gs8_gather(xt, ui, 4));
    }
    const __m256 half = _mm256_set1_ps(0.5f), f16 = _mm256_set1_ps(16.0f);
    const __m256i i16 = gs8_set1(16u), one = gs8_set1(1u);
    __m256 fu = _mm256_sub_ps(u, half), fv = _mm256_sub_ps(v, half);
    __m256i iu = gs8_floor_i(fu), iv = gs8_floor_i(fv);
    __m256i wu = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(fu, _mm256_cvtepi32_ps(iu)), f16));
    __m256i wv = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(fv, _mm256_cvtepi32_ps(iv)), f16));
    wu = _mm256_min_epu32(wu, i16);
    wv = _mm256_min_epu32(wv, i16);
    unsigned ctr = (unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(
                       _mm256_cmpeq_epi32(_mm256_or_si256(wu, wv), _mm256_setzero_si256())));
    ws->bil[0] += (unsigned)__builtin_popcount(mm & ctr);
    ws->bil[1] += (unsigned)__builtin_popcount(mm & ~ctr);
    __m256i ua = gs8_gather(xt, gs8_wrap(iu, d->wms, d->tw, d->minu, d->maxu), 4);
    __m256i rowa, flipa;
    gs8_tex_row(d, L, gs8_wrap(iv, d->wmt, d->th, d->minv, d->maxv), &rowa, &flipa);
    __m256i c00 = gs8_fetch(d, L, TK, rowa, flipa, ua);
    if ((mm & ~ctr) == 0u) return c00; /* all at texel centres */
    __m256i ub = gs8_gather(xt, gs8_wrap(_mm256_add_epi32(iu, one), d->wms, d->tw, d->minu, d->maxu), 4);
    __m256i rowb, flipb;
    gs8_tex_row(d, L, gs8_wrap(_mm256_add_epi32(iv, one), d->wmt, d->th, d->minv, d->maxv), &rowb, &flipb);
    __m256i c10 = gs8_fetch(d, L, TK, rowa, flipa, ub);
    __m256i c01 = gs8_fetch(d, L, TK, rowb, flipb, ua);
    __m256i c11 = gs8_fetch(d, L, TK, rowb, flipb, ub);
    /* gs_bilerp: the weighted sum of a channel is at most 255 * 256 and fits 16 bits */
    const __m256i lo8 = gs8_set1(0x00FF00FFu);
    wu = _mm256_or_si256(wu, _mm256_slli_epi32(wu, 16));
    wv = _mm256_or_si256(wv, _mm256_slli_epi32(wv, 16));
    __m256i nu = _mm256_sub_epi16(gs8_set1(0x00100010u), wu), nv = _mm256_sub_epi16(gs8_set1(0x00100010u), wv);
    __m256i rb = gs8_lerp(gs8_lerp(_mm256_and_si256(c00, lo8), _mm256_and_si256(c10, lo8), nu, wu),
                          gs8_lerp(_mm256_and_si256(c01, lo8), _mm256_and_si256(c11, lo8), nu, wu), nv, wv);
    __m256i ag = gs8_lerp(gs8_lerp(_mm256_srli_epi16(c00, 8), _mm256_srli_epi16(c10, 8), nu, wu),
                          gs8_lerp(_mm256_srli_epi16(c01, 8), _mm256_srli_epi16(c11, 8), nu, wu), nv, wv);
    return _mm256_or_si256(_mm256_srli_epi16(rb, 8), _mm256_andnot_si256(lo8, ag));
}

/* gs_px_pre: DATE and depth test. Returns the surviving lanes; *z is clamped to the Z format. */
GS_AVXI __m256i gs8_pre(const GsDraw *d, __m256i m, int fb_in, GsLine8 fl, GsLine8 zl, __m256i *z, __m256i *oldz) {
    if (d->date && fb_in && d->fb_fmt == FB_32) {
        __m256i s = _mm256_srai_epi32(gs8_load(fl), 31);
        m = d->datm ? _mm256_and_si256(m, s) : _mm256_andnot_si256(s, m);
    } else if (d->date && fb_in && !d->datm) {
        return _mm256_setzero_si256(); /* CT24 reads alpha 0x80 */
    }
    if (d->zte) {
        *z = _mm256_min_epu32(*z, gs8_set1(d->zmax));
        if (d->ztst == 0u) return _mm256_setzero_si256();
        *oldz = gs8_load(zl);
        if (d->ztst != 1u) {
            __m256i o = d->z_fmt == FB_24 ? _mm256_and_si256(*oldz, gs8_set1(0xFFFFFFu)) : *oldz;
            __m256i mx = _mm256_max_epu32(*z, o);
            if (d->ztst == 2u) m = _mm256_and_si256(m, _mm256_cmpeq_epi32(mx, *z));      /* z >= o */
            else               m = _mm256_andnot_si256(_mm256_cmpeq_epi32(mx, o), m);    /* z > o */
        }
    }
    return m;
}

GS_AVXI __m256i gs8_sel16(uint32_t sel, __m256i s, __m256i d) {
    return sel == 0u ? s : sel == 1u ? d : _mm256_setzero_si256();
}

/* gs_px_post for the lanes set in m */
GS_AVXI void gs8_post(const GsDraw *d, __m256i m, int fb_in, GsLine8 fl, GsLine8 zl, __m256i z, __m256i oldz,
                      __m256i vcol, __m256i tc, __m256i fog) {
    const __m256i zero = _mm256_setzero_si256(), c255 = _mm256_set1_epi16(255);
    __m256i sl = _mm256_unpacklo_epi8(vcol, zero), sh = _mm256_unpackhi_epi8(vcol, zero); /* 16-bit channels */
    if (d->textured) {
        __m256i tl = _mm256_unpacklo_epi8(tc, zero), th = _mm256_unpackhi_epi8(tc, zero);
        __m256i rl, rh;
        if (d->tfx == 1u) {
            rl = tl; rh = th;
        } else {
            rl = _mm256_srli_epi16(_mm256_mullo_epi16(tl, sl), 7);
            rh = _mm256_srli_epi16(_mm256_mullo_epi16(th, sh), 7);
            if (d->tfx != 0u) {
                __m256i al = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(sl, 0xFF), 0xFF);
                __m256i ah = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(sh, 0xFF), 0xFF);
                __m256i tal = tl, tah = th; /* alpha: HIGHLIGHT Ta + Af, HIGHLIGHT2 Ta */
                if (d->tfx == 2u) { tal = _mm256_add_epi16(tl, al); tah = _mm256_add_epi16(th, ah); }
                rl = _mm256_blend_epi16(_mm256_add_epi16(rl, al), tal, 0x88);
                rh = _mm256_blend_epi16(_mm256_add_epi16(rh, ah), tah, 0x88);
            }
            rl = _mm256_min_epi16(rl, c255);
            rh = _mm256_min_epi16(rh, c255);
        }
        if (d->tcc) { sl = rl; sh = rh; }
        else { sl = _mm256_blend_epi16(rl, sl, 0x88); sh = _mm256_blend_epi16(rh, sh, 0x88); }
    }
    if (d->fge) {
        __m256i f = _mm256_or_si256(fog, _mm256_slli_epi32(fog, 16));
        __m256i ffl = _mm256_unpacklo_epi32(f, f), ffh = _mm256_unpackhi_epi32(f, f);
        __m256i fc = _mm256_unpacklo_epi8(gs8_set1(d->fogcol), zero);
        __m256i rl = _mm256_add_epi16(_mm256_mullo_epi16(sl, ffl), _mm256_mullo_epi16(fc, _mm256_sub_epi16(c255, ffl)));
        __m256i rh = _mm256_add_epi16(_mm256_mullo_epi16(sh, ffh), _mm256_mullo_epi16(fc, _mm256_sub_epi16(c255, ffh)));
        sl = _mm256_blend_epi16(_mm256_srli_epi16(rl, 8), sl, 0x88);
        sh = _mm256_blend_epi16(_mm256_srli_epi16(rh, 8), sh, 0x88);
    }
    __m256i src = _mm256_packus_epi16(sl, sh);
    __m256i sa = _mm256_srli_epi32(src, 24);
    __m256i mz = m, mf = m, keep = gs8_set1(d->fbmsk);
    if (d->ate && d->atst != 1u) {
        __m256i ref = gs8_set1(d->aref), pass;
        const __m256i ones = _mm256_cmpeq_epi32(zero, zero);
        switch (d->atst) {
            case 0:  pass = zero; break;
            case 2:  pass = _mm256_cmpgt_epi32(ref, sa); break;
            case 3:  pass = _mm256_xor_si256(_mm256_cmpgt_epi32(sa, ref), ones); break;
            case 4:  pass = _mm256_cmpeq_epi32(sa, ref); break;
            case 5:  pass = _mm256_xor_si256(_mm256_cmpgt_epi32(ref, sa), ones); break;
            case 6:  pass = _mm256_cmpgt_epi32(sa, ref); break;
            default: pass = _mm256_xor_si256(_mm256_cmpeq_epi32(sa, ref), ones); break; /* 7 */
        }
        switch (d->afail) {
            case 0:  mz = mf = _mm256_and_si256(m, pass); break;
            case 1:  mz = _mm256_and_si256(m, pass); break;
            case 2:  mf = _mm256_and_si256(m, pass); break;
            default: mz = _mm256_and_si256(m, pass);
                     keep = _mm256_or_si256(keep, _mm256_andnot_si256(pass, gs8_set1(0xFF000000u))); break;
        }
    }
    if (d->zwrite && !_mm256_testz_si256(mz, mz)) {
        if (d->z_fmt == FB_24) mz = _mm256_and_si256(mz, gs8_set1(0x00FFFFFFu));
        gs8_store(zl, _mm256_blendv_epi8(oldz, z, mz));
    }
    if (d->fb_off || !fb_in || _mm256_testz_si256(mf, mf)) return;
    __m256i old = gs8_load(fl);
    if (d->abe) {
        __m256i dst = d->fb_fmt == FB_24 ? _mm256_or_si256(_mm256_and_si256(old, gs8_set1(0x00FFFFFFu)), gs8_set1(0x80000000u)) : old;
        __m256i dl = _mm256_unpacklo_epi8(dst, zero), dh = _mm256_unpackhi_epi8(dst, zero);
        __m256i cl, ch;
        if (d->csel >= 2u) cl = ch = _mm256_set1_epi16((short)d->fix);
        else {
            __m256i xl = d->csel ? dl : sl, xh = d->csel ? dh : sh;
            cl = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(xl, 0xFF), 0xFF);
            ch = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(xh, 0xFF), 0xFF);
        }
        /* ((A - B) * C) >> 7 = ((A - B) << 7) * (C << 2) >> 16, arithmetic, no overflow */
        __m256i bl = _mm256_mulhi_epi16(_mm256_slli_epi16(_mm256_sub_epi16(gs8_sel16(d->asel, sl, dl), gs8_sel16(d->bsel, sl, dl)), 7), _mm256_slli_epi16(cl, 2));
        __m256i bh = _mm256_mulhi_epi16(_mm256_slli_epi16(_mm256_sub_epi16(gs8_sel16(d->asel, sh, dh), gs8_sel16(d->bsel, sh, dh)), 7), _mm256_slli_epi16(ch, 2));
        bl = _mm256_add_epi16(bl, gs8_sel16(d->dsel, sl, dl));
        bh = _mm256_add_epi16(bh, gs8_sel16(d->dsel, sh, dh));
        if (!d->colclamp) { bl = _mm256_and_si256(bl, c255); bh = _mm256_and_si256(bh, c255); }
        __m256i rgb = _mm256_set1_epi32(0x00FFFFFF);
        if (d->pabe) rgb = _mm256_and_si256(rgb, _mm256_srai_epi32(src, 31));
        src = _mm256_blendv_epi8(src, _mm256_packus_epi16(bl, bh), rgb);
    }
    if (d->fba) src = _mm256_or_si256(src, gs8_set1(0x80000000u));
    gs8_store(fl, gs8_bitsel(old, src, _mm256_andnot_si256(keep, mf)));
}

static const int32_t g_lane_no[8] __attribute__((aligned(32))) = { 0, 1, 2, 3, 4, 5, 6, 7 };

/* gs_sprite_rows */
GS_AVXI void gs8_sprite_rows(const GsDraw *d, const GsSpriteSetup *s, const GsVtx *v1, int bk, int bn, GsWStat *wsp,
                             uint64_t *pcnt, const int TK, const int BIL) {
    GsWStat wl = { { 0, 0 } };
    const GsLayout *FL = &g_lay[d->flay], *ZL = &g_lay[d->zlay];
    const uint32_t *fxt = g_fxt[d->flay], *zxt = g_fxt[d->zlay];
    const __m256i lane = _mm256_load_si256((const __m256i *)g_lane_no);
    const __m256i zc = gs8_set1(v1->z), rgba = gs8_set1(v1->rgba), fog = gs8_set1(v1->f & 0xFFu);
    const __m256i x0m = _mm256_set1_epi32(s->x0 - 1), x1m = _mm256_set1_epi32(s->x1);
    if (s->x1 <= s->x0) return;
    for (int32_t y = s->y0; y < s->y1; y++) {
        if (!gs_band_row(y, bk, bn)) { if (bn > 1) y |= 7; continue; }
        *pcnt += (uint64_t)(s->x1 - s->x0);
        if (d->scanmsk >= 2u && (uint32_t)(y & 1) == (d->scanmsk & 1u)) continue;
        __m256 tv = _mm256_set1_ps(s->tv0 + s->dv * ((float)y - s->oy));
        uint32_t frow = gs_lay_row(FL, d->fbase, d->fbwe, (uint32_t)y);
        uint32_t zrow = gs_lay_row(ZL, d->zbase, d->fbwe, (uint32_t)y);
        for (int32_t x = s->x0 & ~7; x < s->x1; x += 8) {
            __m256i xi = _mm256_add_epi32(_mm256_set1_epi32(x), lane);
            __m256i m = _mm256_and_si256(_mm256_cmpgt_epi32(xi, x0m), _mm256_cmpgt_epi32(x1m, xi));
            GsLine8 fl = gs8_line(frow, fxt, x), zl = gs8_line(zrow, zxt, x);
            int fb_in = (uint32_t)x < d->fb_wpx;
            __m256i z = zc, oldz = _mm256_setzero_si256();
            m = gs8_pre(d, m, fb_in, fl, zl, &z, &oldz);
            if (_mm256_testz_si256(m, m)) continue;
            __m256i tc = _mm256_setzero_si256();
            if (d->textured) {
                __m256 tu = _mm256_add_ps(_mm256_set1_ps(s->tu0),
                                          _mm256_mul_ps(_mm256_set1_ps(s->du), _mm256_sub_ps(_mm256_cvtepi32_ps(xi), _mm256_set1_ps(s->ox))));
                tc = gs8_sample(d, &wl, TK, BIL, m, tu, tv);
            }
            gs8_post(d, m, fb_in, fl, zl, z, oldz, rgba, tc, fog);
        }
    }
    wsp->bil[0] += wl.bil[0]; wsp->bil[1] += wl.bil[1];
}

/* Interpolated attribute b0 * a0 + b1 * a1 + b2 * a2 */
GS_AVXI __m256 gs8_attr(const __m256 b[3], float a0, float a1, float a2) {
    return _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(b[0], _mm256_set1_ps(a0)), _mm256_mul_ps(b[1], _mm256_set1_ps(a1))),
                         _mm256_mul_ps(b[2], _mm256_set1_ps(a2)));
}
GS_AVXI __m256i gs8_chan(const __m256 b[3], const GsVtx *v0, const GsVtx *v1, const GsVtx *v2, int sh) {
    __m256 f = gs8_attr(b, (float)((v0->rgba >> sh) & 0xFFu), (float)((v1->rgba >> sh) & 0xFFu), (float)((v2->rgba >> sh) & 0xFFu));
    return _mm256_slli_epi32(_mm256_and_si256(_mm256_cvttps_epi32(f), gs8_set1(0xFFu)), sh);
}

/* gs_tri_rows */
GS_AVXI void gs8_tri_rows(const GsDraw *d, const GsVtx *v0, const GsVtx *v1, const GsVtx *v2, uint32_t flat_rgba,
                          int bk, int bn, GsWStat *wsp, const int TK, const int BIL) {
    int32_t minx, maxx, miny, maxy;
    gs_tri_bounds(d, v0, v1, v2, &minx, &maxx, &miny, &maxy);
    if (minx > maxx || miny > maxy) return;
    int64_t area = edge_fn(v0->x, v0->y, v1->x, v1->y, v2->x, v2->y);
    GsWStat wl = { { 0, 0 } };
    const __m256 inv_area = _mm256_set1_ps(1.0f / (float)area);
    const __m256d inv_area_d = _mm256_set1_pd(1.0 / (double)area);
    const int zflat = (v0->z == v1->z && v1->z == v2->z);
    const GsLayout *FL = &g_lay[d->flay], *ZL = &g_lay[d->zlay];
    const uint32_t *fxt = g_fxt[d->flay], *zxt = g_fxt[d->zlay];
    uint64_t cnt = 0;

    /* Edge e (a -> b): w(x, y) = A*x + B*y + C (all exact in double), inside when w + bias >= 0. */
    const GsVtx *ea[3] = { v1, v2, v0 }, *eb[3] = { v2, v0, v1 };
    _Alignas(32) double Av[4], Bv[4], Cv[4], bias[4];
    for (int e = 0; e < 3; e++) {
        int32_t dy = eb[e]->y - ea[e]->y, dx = eb[e]->x - ea[e]->x;
        bias[e] = ((dy > 0) || (dy == 0 && dx < 0)) ? 0.0 : -1.0;
        Av[e] = (double)(16 * (int64_t)dy);
        Bv[e] = (double)(-16 * (int64_t)dx);
        Cv[e] = (double)(-(int64_t)ea[e]->x * dy + (int64_t)ea[e]->y * dx);
    }
    Av[3] = 1.0; Bv[3] = 0.0; Cv[3] = 0.0; bias[3] = 0.0; /* x >= 0 */
    const __m256d A = _mm256_load_pd(Av), B = _mm256_load_pd(Bv), Cb = _mm256_add_pd(_mm256_load_pd(Cv), _mm256_load_pd(bias));
    const __m256d zd0 = _mm256_setzero_pd();
    const __m256d apos = _mm256_cmp_pd(A, zd0, _CMP_GT_OQ), aneg = _mm256_cmp_pd(A, zd0, _CMP_LT_OQ);
    const __m256d azero = _mm256_cmp_pd(A, zd0, _CMP_EQ_OQ);
    const __m256d adiv = _mm256_blendv_pd(A, _mm256_set1_pd(1.0), azero);
    const __m256d dmin = _mm256_set1_pd((double)minx), dmax = _mm256_set1_pd((double)maxx), dnone = _mm256_set1_pd(-1.0);
    const __m256d k0 = _mm256_setr_pd(0, 1, 2, 3), k1 = _mm256_setr_pd(4, 5, 6, 7);
    __m256d s0[3], s1[3];
    for (int e = 0; e < 3; e++) {
        s0[e] = _mm256_mul_pd(_mm256_set1_pd(Av[e]), k0);
        s1[e] = _mm256_mul_pd(_mm256_set1_pd(Av[e]), k1);
    }
    const __m256d dz0 = _mm256_set1_pd((double)v0->z), dz1 = _mm256_set1_pd((double)v1->z), dz2 = _mm256_set1_pd((double)v2->z);
    const __m256i lane = _mm256_load_si256((const __m256i *)g_lane_no);

    for (int32_t y = miny; y <= maxy; y++) {
        if (!gs_band_row(y, bk, bn)) { if (bn > 1) y |= 7; continue; }
        /* Span of the row: x >= -C/A for A > 0, x <= -C/A for A < 0. The double quotient cannot be
         * rounded onto a wrong integer while it is in pixel range (|C| < 2^41, |A| < 2^21), and
         * out of range it is clamped to the bounds. */
        __m256d c = _mm256_add_pd(Cb, _mm256_mul_pd(B, _mm256_set1_pd((double)y)));
        __m256d q = _mm256_div_pd(_mm256_sub_pd(zd0, c), adiv);
        __m256d l = _mm256_blendv_pd(dmin, _mm256_max_pd(dmin, _mm256_round_pd(q, _MM_FROUND_TO_POS_INF | _MM_FROUND_NO_EXC)), apos);
        __m256d r = _mm256_blendv_pd(dmax, _mm256_min_pd(dmax, _mm256_round_pd(q, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC)), aneg);
        r = _mm256_blendv_pd(r, dnone, _mm256_and_pd(azero, _mm256_cmp_pd(c, zd0, _CMP_LT_OQ)));
        __m128d l2 = _mm_max_pd(_mm256_castpd256_pd128(l), _mm256_extractf128_pd(l, 1));
        __m128d r2 = _mm_min_pd(_mm256_castpd256_pd128(r), _mm256_extractf128_pd(r, 1));
        double dl = _mm_cvtsd_f64(_mm_max_sd(l2, _mm_unpackhi_pd(l2, l2)));
        double dr = _mm_cvtsd_f64(_mm_min_sd(r2, _mm_unpackhi_pd(r2, r2)));
        if (dl > dr) continue;
        int32_t xl = (int32_t)dl, xr = (int32_t)dr;
        cnt += (uint64_t)(xr - xl + 1);
        if (d->scanmsk >= 2u && (uint32_t)(y & 1) == (d->scanmsk & 1u)) continue;
        uint32_t frow = gs_lay_row(FL, d->fbase, d->fbwe, (uint32_t)y);
        uint32_t zrow = gs_lay_row(ZL, d->zbase, d->fbwe, (uint32_t)y);
        const __m256i xlm = _mm256_set1_epi32(xl - 1), xrm = _mm256_set1_epi32(xr + 1);
        for (int32_t x = xl & ~7; x <= xr; x += 8) {
            __m256i xi = _mm256_add_epi32(_mm256_set1_epi32(x), lane);
            __m256i m = _mm256_and_si256(_mm256_cmpgt_epi32(xi, xlm), _mm256_cmpgt_epi32(xrm, xi));
            __m256d w0[3], w1[3];
            for (int e = 0; e < 3; e++) {
                __m256d base = _mm256_set1_pd(Cv[e] + Bv[e] * (double)y + Av[e] * (double)x);
                w0[e] = _mm256_add_pd(base, s0[e]);
                w1[e] = _mm256_add_pd(base, s1[e]);
            }
            __m256i z;
            if (zflat) z = gs8_set1(v0->z);
            else {
                const __m256d h = _mm256_set1_pd(0.5), zmax = _mm256_set1_pd(4294967295.0), off = _mm256_set1_pd(2147483648.0);
                __m256d za = _mm256_add_pd(_mm256_mul_pd(_mm256_add_pd(_mm256_add_pd(_mm256_mul_pd(w0[0], dz0), _mm256_mul_pd(w0[1], dz1)),
                                                                       _mm256_mul_pd(w0[2], dz2)), inv_area_d), h);
                __m256d zb = _mm256_add_pd(_mm256_mul_pd(_mm256_add_pd(_mm256_add_pd(_mm256_mul_pd(w1[0], dz0), _mm256_mul_pd(w1[1], dz1)),
                                                                       _mm256_mul_pd(w1[2], dz2)), inv_area_d), h);
                za = _mm256_round_pd(_mm256_max_pd(_mm256_min_pd(za, zmax), zd0), _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
                zb = _mm256_round_pd(_mm256_max_pd(_mm256_min_pd(zb, zmax), zd0), _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
                z = _mm256_set_m128i(_mm256_cvttpd_epi32(_mm256_sub_pd(zb, off)), _mm256_cvttpd_epi32(_mm256_sub_pd(za, off)));
                z = _mm256_xor_si256(z, gs8_set1(0x80000000u));
            }
            GsLine8 fl = gs8_line(frow, fxt, x), zl = gs8_line(zrow, zxt, x);
            int fb_in = (uint32_t)x < d->fb_wpx;
            __m256i oldz = _mm256_setzero_si256();
            m = gs8_pre(d, m, fb_in, fl, zl, &z, &oldz);
            if (_mm256_testz_si256(m, m)) continue;

            __m256 b[3];
            for (int e = 0; e < 3; e++)
                b[e] = _mm256_mul_ps(_mm256_set_m128(_mm256_cvtpd_ps(w1[e]), _mm256_cvtpd_ps(w0[e])), inv_area);
            __m256i col;
            if (d->gouraud) {
                col = _mm256_or_si256(_mm256_or_si256(gs8_chan(b, v0, v1, v2, 0), gs8_chan(b, v0, v1, v2, 8)),
                                      _mm256_or_si256(gs8_chan(b, v0, v1, v2, 16), gs8_chan(b, v0, v1, v2, 24)));
            } else col = gs8_set1(flat_rgba);
            __m256i fog = gs8_set1(0xFFu);
            if (d->fge) fog = _mm256_and_si256(_mm256_cvttps_epi32(gs8_attr(b, (float)v0->f, (float)v1->f, (float)v2->f)), fog);
            __m256i tc = _mm256_setzero_si256();
            if (d->textured) {
                __m256 tu, tv;
                if (d->use_uv) {
                    tu = gs8_attr(b, v0->u, v1->u, v2->u);
                    tv = gs8_attr(b, v0->v, v1->v, v2->v);
                } else {
                    const __m256 one = _mm256_set1_ps(1.0f);
                    __m256 qq = gs8_attr(b, v0->q, v1->q, v2->q);
                    __m256 iq = _mm256_blendv_ps(one, _mm256_div_ps(one, qq), _mm256_cmp_ps(qq, _mm256_setzero_ps(), _CMP_NEQ_UQ));
                    tu = _mm256_mul_ps(_mm256_mul_ps(gs8_attr(b, v0->s, v1->s, v2->s), iq), _mm256_set1_ps((float)d->tw));
                    tv = _mm256_mul_ps(_mm256_mul_ps(gs8_attr(b, v0->t, v1->t, v2->t), iq), _mm256_set1_ps((float)d->th));
                }
                tc = gs8_sample(d, &wl, TK, BIL, m, tu, tv);
            }
            gs8_post(d, m, fb_in, fl, zl, z, oldz, col, tc, fog);
        }
    }
    wsp->bil[0] += wl.bil[0]; wsp->bil[1] += wl.bil[1];
    if (d->stat && cnt) InterlockedAdd64((volatile LONG64 *)&d->stat->px, (LONG64)cnt);
}

/* Constant fill of [x0, x1) of one row of a 32-bit layout: bits set in keep are preserved. */
GS_AVX static void gs8_fill_row(uint32_t row, const uint32_t *xt, int32_t x0, int32_t x1, uint32_t val, uint32_t keep) {
    const __m256i lane = _mm256_load_si256((const __m256i *)g_lane_no), v = gs8_set1(val), k = gs8_set1(keep);
    const __m256i x0m = _mm256_set1_epi32(x0 - 1), x1m = _mm256_set1_epi32(x1);
    for (int32_t x = x0 & ~7; x < x1; x += 8) {
        GsLine8 l = gs8_line(row, xt, x);
        if (!keep && x >= x0 && x + 8 <= x1) { gs8_store(l, v); continue; }
        __m256i xi = _mm256_add_epi32(_mm256_set1_epi32(x), lane);
        __m256i m = _mm256_and_si256(_mm256_cmpgt_epi32(xi, x0m), _mm256_cmpgt_epi32(x1m, xi));
        gs8_store(l, gs8_bitsel(gs8_load(l), v, _mm256_andnot_si256(k, m)));
    }
}

#define GS8_VARIANTS(X) X(ct32n, TK_CT32, 0) X(ct32b, TK_CT32, 1) X(t8n, TK_T8, 0) X(t8b, TK_T8, 1) \
                        X(t4n, TK_T4, 0) X(t4b, TK_T4, 1) X(genn, TK_GEN, 0) X(genb, TK_GEN, 1)
#define GS8_DEF(name, tk, bil) \
    GS_AVX static __attribute__((noinline)) void gs8_tri_##name(const GsDraw *d, const GsVtx *v0, const GsVtx *v1, const GsVtx *v2, \
                                                                uint32_t flat, int bk, int bn, GsWStat *ws) { \
        gs8_tri_rows(d, v0, v1, v2, flat, bk, bn, ws, tk, bil); } \
    GS_AVX static __attribute__((noinline)) void gs8_spr_##name(const GsDraw *d, const GsSpriteSetup *s, const GsVtx *v1, \
                                                                int bk, int bn, GsWStat *ws, uint64_t *pcnt) { \
        gs8_sprite_rows(d, s, v1, bk, bn, ws, pcnt, tk, bil); }
GS8_VARIANTS(GS8_DEF)
#define GS8_TRI(name, tk, bil) gs8_tri_##name,
#define GS8_SPR(name, tk, bil) gs8_spr_##name,
typedef void (*Gs8TriFn)(const GsDraw *, const GsVtx *, const GsVtx *, const GsVtx *, uint32_t, int, int, GsWStat *);
typedef void (*Gs8SprFn)(const GsDraw *, const GsSpriteSetup *, const GsVtx *, int, int, GsWStat *, uint64_t *);
static const Gs8TriFn g_gs8_tri[8] = { GS8_VARIANTS(GS8_TRI) }; /* [TK * 2 + bilinear] */
static const Gs8SprFn g_gs8_spr[8] = { GS8_VARIANTS(GS8_SPR) };

static int gs_have_avx2(void) { /* MOH_GS_SIMD=0: scalar loops only */
    static int s = -1;
    if (s < 0) {
        const char *e = getenv("MOH_GS_SIMD");
        __builtin_cpu_init();
        s = !(e && *e == '0') && __builtin_cpu_supports("avx2");
    }
    return s;
}

/* ---- Uploads -----------------------------------------------------------------------------------
 * A column is 64 consecutive bytes of VRAM holding a small rectangle: 8x2 PSMCT32, 16x2 PSMCT16,
 * 16x4 PSMT8 or 32x4 PSMT4 pixels. Its bytes are a fixed permutation of the transferred pixels; the
 * shuffle masks are derived from the reference address functions. */
typedef struct {
    uint8_t shuf[2][8][64]; /* [bit 2 of y][16-byte source][output byte]: pshufb index or 0x80 */
    int cw, ch;             /* column size in pixels */
    int rb;                 /* bytes per column row */
} GsColShuf;

static void gs8_col_init(GsColShuf *t, int l) {
    memset(t->shuf, 0x80, sizeof t->shuf);
    int bits = (l == LAY_4) ? 4 : (l == LAY_8) ? 8 : (l == LAY_32 || l == LAY_32Z) ? 32 : 16;
    t->rb = bits >= 16 ? 32 : 16;
    t->cw = t->rb * 8 / bits;
    t->ch = 64 / t->rb;
    for (int par = 0; par < 2; par++)
        for (int y = 0; y < t->ch; y++)
            for (int x = 0; x < t->cw; x++) {
                uint32_t a = gs_lay_ref(l, (uint32_t)x, (uint32_t)(y + par * 4));
                if (bits == 4) { /* sources: low and high nibbles of each row */
                    t->shuf[par][y * 2 + (x & 1)][(a >> 1) & 63u] = (uint8_t)(x >> 1);
                    continue;
                }
                for (int b = 0; b < bits / 8; b++) {
                    int src = y * t->rb + x * (bits / 8) + b;
                    t->shuf[par][src >> 4][(a & 63u) + (uint32_t)b] = (uint8_t)(src & 15);
                }
            }
}

/* Transfer as many whole column rows as possible; returns the qwords used (0: use gs_hwreg_write64). */
GS_AVX static uint32_t gs8_upload(const uint8_t *data, uint32_t qwc) {
    static GsColShuf s_cs[LAY_N];
    static uint8_t s_init[LAY_N];
    int l;
    switch (g_dpsm) {
        case 0x00: l = LAY_32; break;   case 0x30: l = LAY_32Z; break;
        case 0x02: l = LAY_16; break;   case 0x32: l = LAY_16Z; break;
        case 0x0A: l = LAY_16S; break;  case 0x3A: l = LAY_16SZ; break;
        case 0x13: l = LAY_8; break;    case 0x14: l = LAY_4; break;
        default: return 0;
    }
    gs_lay_init();
    GsColShuf *t = &s_cs[l];
    if (!s_init[l]) { gs8_col_init(t, l); s_init[l] = 1; }
    const uint32_t cw = (uint32_t)t->cw, ch = (uint32_t)t->ch, w = g_rrw;
    if (g_trx_x || w % cw || g_dsax % cw || (g_dsay + g_trx_y) % ch) return 0;
    const uint32_t stride = w / cw * (uint32_t)t->rb;
    uint32_t avail = qwc * 16u / stride, left = g_rrh - g_trx_y;
    uint32_t rows = (avail < left ? avail : left) / ch * ch;
    if (!rows) return 0;
    const GsLayout *L = &g_lay[l];
    const uint32_t bwe0 = L->half_bw ? (g_dbw + 1u) >> 1 : g_dbw, bwe = bwe0 ? bwe0 : 1u;
    const uint32_t base = g_dbp * (l == LAY_4 ? 512u : 256u);
    const __m256i nib = _mm256_set1_epi8(15);
    for (uint32_t r = 0; r < rows; r += ch) {
        const uint8_t *src = data + (size_t)r * stride;
        uint32_t y = g_dsay + g_trx_y + r;
        const uint8_t (*sh)[64] = t->shuf[(y >> 2) & 1u & L->sel];
        for (uint32_t x = 0; x < w; x += cw, src += t->rb) {
            uint32_t a = gs_lay_addr(L, base, bwe, g_dsax + x, y);
            if (l == LAY_4) a >>= 1;
            uint8_t *dst = g_vram + (a & ~63u);
            __m256i o0 = _mm256_setzero_si256(), o1 = o0;
            if (l == LAY_4) {
                __m256i h0 = o0, h1 = o0;
                for (int i = 0; i < 4; i++) {
                    __m256i v = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)(src + (size_t)i * stride)));
                    __m256i e = _mm256_and_si256(v, nib), o = _mm256_and_si256(_mm256_srli_epi16(v, 4), nib);
                    const uint8_t *me = sh[i * 2], *mo = sh[i * 2 + 1];
                    __m256i p0 = _mm256_or_si256(_mm256_shuffle_epi8(e, _mm256_loadu_si256((const __m256i *)me)),
                                                 _mm256_shuffle_epi8(o, _mm256_loadu_si256((const __m256i *)mo)));
                    __m256i p1 = _mm256_or_si256(_mm256_shuffle_epi8(e, _mm256_loadu_si256((const __m256i *)(me + 32))),
                                                 _mm256_shuffle_epi8(o, _mm256_loadu_si256((const __m256i *)(mo + 32))));
                    if (i < 2) { o0 = _mm256_or_si256(o0, p0); o1 = _mm256_or_si256(o1, p1); } /* rows 0, 1: low nibbles */
                    else       { h0 = _mm256_or_si256(h0, p0); h1 = _mm256_or_si256(h1, p1); }
                }
                o0 = _mm256_or_si256(o0, _mm256_slli_epi16(h0, 4));
                o1 = _mm256_or_si256(o1, _mm256_slli_epi16(h1, 4));
            } else {
                for (int i = 0; i < 4; i++) {
                    const uint8_t *q = t->rb == 32 ? src + (size_t)(i >> 1) * stride + (i & 1) * 16 : src + (size_t)i * stride;
                    __m256i v = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)q));
                    o0 = _mm256_or_si256(o0, _mm256_shuffle_epi8(v, _mm256_loadu_si256((const __m256i *)sh[i])));
                    o1 = _mm256_or_si256(o1, _mm256_shuffle_epi8(v, _mm256_loadu_si256((const __m256i *)(sh[i] + 32))));
                }
            }
            _mm256_store_si256((__m256i *)dst, o0);
            _mm256_store_si256((__m256i *)(dst + 32), o1);
        }
    }
    g_hwreg_bytes += (uint64_t)rows * stride;
    g_trx_y += rows;
    if (g_trx_y >= g_rrh) g_trx_active = 0;
    return rows * stride / 16u;
}
