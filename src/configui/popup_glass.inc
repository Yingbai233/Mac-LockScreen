// Wallpaper-page popup menus: real liquid glass over the app's own rendered pixels.
// Included by main.cpp after the shared blur helpers.  The optics follow the lock-screen
// password capsule: rounded-rect SDF, edge-ring refraction, RGB dispersion, soft shoulder,
// directional rim light and dither.  Colour comes from the actual page behind the menu.

// Slot 0 is the real popup over the app's pixels. Slots 1/2 are the developer-only
// read-only material previews over white / the geometric test picture.
// One optics kernel serves each material instance with its own parameters, bitmap cache
// and clean backdrop.  The menu wrapper below keeps its original cache keys and visuals.
// Static lens geometry: shape, refraction directions, rim constants and the final
// colour transform do not depend on the pixels behind the glass.  Build them once per
// material/shape and reuse on every scrolling frame instead of recomputing thousands of
// square roots, exponentials and powers for each pixel.
struct LiquidLensGeometry {
    int pw = 0, ph = 0;
    std::vector<float> m;
    std::vector<float> sx[3], sy[3];
    std::vector<float> A[3], B[3];
};
static std::unordered_map<std::wstring, std::shared_ptr<LiquidLensGeometry>> g_liquidLensGeometry;

static bool DrawLiquidGlassCore(const D2D1_RECT_F& rc, float radius, int previewBg,
                                const PopupGlassParams& p, bool materialLoaded, const wchar_t* keyPrefix,
                                const std::vector<BYTE>& backdrop, UINT backdropStride,
                                int backdropW, int backdropH,
                                ComPtr<IWICBitmap>* cacheBmp, std::wstring* cacheKey) {
    if (g_bgOnly) return false;
    const float lw = rc.right - rc.left, lh = rc.bottom - rc.top;
    if (lw < 8.f || lh < 8.f || !g_wic || !g_rt) return false;
    if (previewBg == 0 && (backdrop.empty() || backdropW <= 0 || backdropH <= 0)) return false;
    if (previewBg < 0 || previewBg > 2) return false;
    const float S = g_scale;
    const int pw = (std::max)(8, (int)lroundf(lw * S));
    const int ph = (std::max)(8, (int)lroundf(lh * S));
    if (pw > 1200 || ph > 1600) return false;

    // Compute the actual optical footprint first.  The old code reserved and hashed a
    // p.bend-sized border even when the configured refraction amplitude was much smaller.
    // Only pixels that can reach the lens through its blur kernel or its displacement are
    // needed.  Trimming the unused border leaves every sampled/blurred lens pixel intact,
    // while making the cache independent of distant animated content (wallpaper lanes).
    const float blurSigma = (std::max)(0.0f, (float)p.blur * S);
    // "背景模糊 sigma" really is a Gaussian standard deviation.  Three successive
    // separable box blurs approximate it; choose the three integer radii nearest to the
    // requested sigma.  This is the original kernel, unchanged.
    int blurR[3] = {0, 0, 0};
    if (blurSigma > 0.2f) {
        const int base = (std::max)(0, (int)floorf(sqrtf(blurSigma * blurSigma + 0.25f) - 0.5f));
        double bestErr = 1e30;
        for (int mask = 0; mask < 8; ++mask) {
            int rr[3]; double variance = 0.0;
            for (int k = 0; k < 3; ++k) {
                rr[k] = base + ((mask >> k) & 1);
                variance += (double)rr[k] * (double)(rr[k] + 1) / 3.0;
            }
            const double err = fabs(variance - (double)blurSigma * (double)blurSigma);
            if (err < bestErr) {
                bestErr = err;
                for (int k = 0; k < 3; ++k) blurR[k] = rr[k];
            }
        }
    }
    const int blurSupport = blurR[0] + blurR[1] + blurR[2];

    // Original optical profile.  Its real maximum displacement is amp (times 1+dispersion
    // for the red/blue rays), not the bend slider's upper bound.
    const float bevel = p.edge > 0 ? (float)p.edge * S : (float)p.height * S * 2.5f;
    const float bevelField = (std::max)(2.f, (std::min)(bevel, (std::min)((float)pw, (float)ph) * 0.45f));
    const float ringField = (std::max)(2.f, (std::min)(bevelField * 0.6f, (std::min)((float)pw, (float)ph) * 0.24f));
    const float refractK = (std::max)(0.1f, (std::min)((float)p.refract / 32.f, 3.5f));
    float amp = ringField * 0.45f * refractK;
    const float maxOff = (float)p.bend * 3.f * S;
    if (amp > maxOff) amp = maxOff;
    const float disp = (float)p.dispersion / 100.f;
    const float rimK = (float)p.rimLight / 100.f, rimDarkK = (float)p.rimDark / 100.f;
    // Never enlarge the original footprint: with extreme dispersion the previous ray
    // sampler intentionally clamped at its bend-sized border.  Keeping that ceiling makes
    // this a pure cache/footprint optimization, not an optical change.
    const int maxBendPx = (std::min)((int)ceilf((float)p.bend * 3.f * S),
                                     (int)ceilf(amp * (1.f + disp)));
    // The complete blur support plus the largest ray displacement, with the original
    // safety margin.  Any content outside this footprint cannot affect an output pixel.
    const int margin = maxBendPx + blurSupport + 4;
    const int rw = pw + margin * 2, rh = ph + margin * 2;
    const int ax0 = (int)floorf(rc.left * S) - margin, ay0 = (int)floorf(rc.top * S) - margin;

    // Invalidate only when a source pixel inside the actual optical footprint changes,
    // or when size/DPI/material parameters change.  Previously this hashed a much wider
    // 72 px halo, so scrolling content that was sampled but optically unused rebuilt it.
    unsigned int bh = 2166136261u;
    const int hx0 = (std::max)(0, ax0), hx1 = (std::min)(backdropW, ax0 + rw);
    const int hy0 = (std::max)(0, ay0), hy1 = (std::min)(backdropH, ay0 + rh);
    if (previewBg == 0) {
        for (int y = hy0; y < hy1; y += 2)
            for (int x = hx0; x < hx1; x += 2) {
                const BYTE* q = &backdrop[(size_t)y * backdropStride + (size_t)x * 4];
                bh = (bh ^ q[0]) * 16777619u; bh = (bh ^ q[1]) * 16777619u; bh = (bh ^ q[2]) * 16777619u;
            }
    }
    wchar_t kb[512];
    int kn = swprintf_s(kb, L"%ls8|%d|%d|%.3f|%.2f|rw%d", keyPrefix, pw, ph, S, radius, p.rimWidth);
    auto keyPart = [&](int v) {
        if (kn > 0 && kn < 500) kn += swprintf_s(kb + kn, (size_t)(512 - kn), L"|%d", v);
    };
    keyPart(p.blur); keyPart(p.refract); keyPart(p.bend); keyPart(p.dispersion);
    keyPart(p.height); keyPart(p.edge); keyPart(p.tint); keyPart(p.tintDark);
    keyPart(p.whiteMask); keyPart(p.lift); keyPart(p.bias); keyPart(p.rimLight); keyPart(p.rimDark);
    keyPart(p.glare); keyPart(p.top); keyPart(p.dim); keyPart((int)materialLoaded); keyPart(previewBg);
    keyPart((int)floorf(rc.left * S)); keyPart((int)floorf(rc.top * S));
    std::wstring geomKey(kb, (size_t)(kn > 0 ? kn : 0));
    if (kn > 0 && kn < 500) swprintf_s(kb + kn, (size_t)(512 - kn), L"|%08X", bh);

    std::shared_ptr<LiquidLensGeometry> geom;
    {
        auto gi = g_liquidLensGeometry.find(geomKey);
        if (gi != g_liquidLensGeometry.end()) geom = gi->second;
        if (!geom) {
            if (g_liquidLensGeometry.size() > 12) g_liquidLensGeometry.clear();
            geom = std::make_shared<LiquidLensGeometry>();
            geom->pw = pw; geom->ph = ph;
            const size_t gn = (size_t)pw * (size_t)ph;
            const float cx = pw * 0.5f, cy = ph * 0.5f;
            const float rad = (std::min)(radius * S, (std::min)(cx, cy));
            auto sd = [&](float sx, float sy) -> float {
                const float qx = fabsf(sx - cx) - (cx - rad);
                const float qy = fabsf(sy - cy) - (cy - rad);
                const float ax = qx > 0.f ? qx : 0.f, ay = qy > 0.f ? qy : 0.f;
                float ins = qx > qy ? qx : qy;
                if (ins > 0.f) ins = 0.f;
                return -(sqrtf(ax * ax + ay * ay) + ins - rad);
            };
            geom->m.assign(gn, 0.f);
            for (int c = 0; c < 3; ++c) { geom->sx[c].assign(gn, 0.f); geom->sy[c].assign(gn, 0.f); geom->A[c].assign(gn, 0.f); geom->B[c].assign(gn, 0.f); }
            const float wm = (std::max)(0.f, (std::min)((float)p.whiteMask / 100.f, 1.f));
            const float whiteA = 1.f - wm;
            const float rimWidthPx = (float)p.rimWidth * 0.1f;
            auto buildRows = [&](int yb, int ye) {
            for (int y = yb; y < ye; ++y) {
                const float fy = y + 0.5f;
                for (int x = 0; x < pw; ++x) {
                    const size_t i = (size_t)y * pw + x;
                    const float fx = x + 0.5f;
                    const float d0 = sd(fx, fy);
                    float m = d0 + 0.5f; m = m < 0.f ? 0.f : (m > 1.f ? 1.f : m);
                    if (m <= 0.001f) continue;
                    geom->m[i] = m;
                    float ddx = sd(fx + 1.f, fy) - sd(fx - 1.f, fy);
                    float ddy = sd(fx, fy + 1.f) - sd(fx, fy - 1.f);
                    const float dl = sqrtf(ddx * ddx + ddy * ddy);
                    if (dl > 1e-6f) { ddx /= dl; ddy /= dl; }
                    float tt = 1.f - d0 / ringField;
                    tt = tt < 0.f ? 0.f : (tt > 1.f ? 1.f : tt);
                    const float prof = tt > 0.f ? powf(tt, 2.2f) : 0.f;
                    const float ox = ddx * prof * amp, oy = ddy * prof * amp;
                    for (int c = 0; c < 3; ++c) {
                        const float ray = c == 0 ? 1.f + disp : (c == 2 ? 1.f - disp : 1.f);
                        float gx = margin + fx + ox * ray - 0.5f;
                        float gy = margin + fy + oy * ray - 0.5f;
                        gx = (std::max)(0.f, (std::min)(gx, (float)rw - 1.001f));
                        gy = (std::max)(0.f, (std::min)(gy, (float)rh - 1.001f));
                        geom->sx[c][i] = gx; geom->sy[c][i] = gy;
                    }
                    const float facing = ddx * 0.6f + ddy * 0.8f;
                    const float lit = facing > 0.f ? facing : 0.f;
                    const float back = facing < 0.f ? -facing : 0.f;
                    const float dpx = d0 > 0.f ? d0 : 0.f;
                    const float edgeWell = rimWidthPx > 0.f ? expf(-dpx / (rimWidthPx * 2.18f * S)) : 0.f;
                    const float band = rimWidthPx > 0.f ? expf(-dpx / (rimWidthPx * S)) : 0.f;
                    float wt = 1.f - dpx / (0.9f * bevelField);
                    const float wide = wt > 0.f ? wt * wt * wt : 0.f;
                    const float hi = band * rimK * 0.9f * 1.7f * (0.88f + 0.12f * lit * lit) + wide * rimK * 0.14f;
                    const float lo = powf(back, 1.8f) * wide * rimDarkK * 0.16f;
                    const float well[3] = {1.f - 0.130f * edgeWell, 1.f - 0.112f * edgeWell, 1.f - 0.082f * edgeWell};
                    for (int c = 0; c < 3; ++c) {
                        geom->A[c][i] = whiteA * well[c] * (1.f - hi) * (1.f - lo);
                        geom->B[c][i] = (wm * well[c] * (1.f - hi) + hi) * (1.f - lo);
                    }
                }
            }
            };
            GlassParallelItems(ph, 8, buildRows);
            g_liquidLensGeometry.emplace(geomKey, geom);
        }
    }

    if (cacheKey[previewBg] != kb || !cacheBmp[previewBg]) {
        const size_t rn = (size_t)rw * (size_t)rh;
        std::vector<float> er(rn), eg(rn), eb(rn), tmp(rn);
        auto loadAndDecode = [&](int yb, int ye) {
        for (int y = yb; y < ye; ++y) {
            int sy = ay0 + y;
            if (previewBg == 0) sy = sy < 0 ? 0 : (sy >= backdropH ? backdropH - 1 : sy);
            for (int x = 0; x < rw; ++x) {
                int sx = ax0 + x;
                if (previewBg == 0) sx = sx < 0 ? 0 : (sx >= backdropW ? backdropW - 1 : sx);
                const size_t k = (size_t)y * rw + x;
                if (previewBg == 1) {
                    er[k] = 1.f; eg[k] = 1.f; eb[k] = 1.f;
                } else if (previewBg == 2) {
                    // Same generator as the geometric half drawn behind the menu.
                    DebugGeoPixel(sx, sy, er[k], eg[k], eb[k]);
                } else {
                    const BYTE* q = &backdrop[(size_t)sy * backdropStride + (size_t)sx * 4];
                    const float a = (float)q[3] * (1.f / 255.f);
                    const float inv = a > 0.001f ? 1.f / (a * 255.f) : 0.f;
                    er[k] = (float)q[2] * inv; eg[k] = (float)q[1] * inv; eb[k] = (float)q[0] * inv;
                }
            }
            // Match the search preview: mix in linear light and encode the sampled colours back
            // to sRGB before the white veil.  This keeps high Gaussian settings luminous.
            for (size_t i = (size_t)y * rw; i < (size_t)(y + 1) * rw; ++i) {
                er[i] = GlassSrgbToLinear(er[i]);
                eg[i] = GlassSrgbToLinear(eg[i]);
                eb[i] = GlassSrgbToLinear(eb[i]);
            }
        }
        };
        GlassParallelItems(rh, 8, loadAndDecode);
        if (blurSupport > 0) {
            std::vector<float>* chans[3] = { &er, &eg, &eb };
            for (auto* ch : chans) {
                for (int pass = 0; pass < 3; ++pass) {
                    const int r = blurR[pass];
                    if (r <= 0) continue;
                    BoxBlurH(ch->data(), tmp.data(), rw, rh, r);
                    BoxBlurV(tmp.data(), ch->data(), rw, rh, r);
                }
            }
        }
        auto sampleAt = [&](float fx, float fy, float& rr, float& gg, float& bb) {
            float gx = fx - 0.5f, gy = fy - 0.5f;
            gx = (std::max)(0.0f, (std::min)(gx, (float)rw - 1.001f));
            gy = (std::max)(0.0f, (std::min)(gy, (float)rh - 1.001f));
            const int x0 = (int)gx, y0 = (int)gy;
            const int x1 = (std::min)(x0 + 1, rw - 1), y1 = (std::min)(y0 + 1, rh - 1);
            const float tx = gx - x0, ty = gy - y0;
            const size_t i00 = (size_t)y0 * rw + x0, i10 = (size_t)y0 * rw + x1;
            const size_t i01 = (size_t)y1 * rw + x0, i11 = (size_t)y1 * rw + x1;
            auto bil = [&](const std::vector<float>& a) {
                const float a0 = a[i00] + (a[i10] - a[i00]) * tx;
                const float a1 = a[i01] + (a[i11] - a[i01]) * tx;
                return a0 + (a1 - a0) * ty;
            };
            rr = bil(er); gg = bil(eg); bb = bil(eb);
        };

        const float cx = pw * 0.5f, cy = ph * 0.5f;
        const float rad = (std::min)(radius * S, (std::min)(cx, cy));
        auto sd = [&](float sx, float sy) -> float {
            const float qx = fabsf(sx - cx) - (cx - rad);
            const float qy = fabsf(sy - cy) - (cy - rad);
            const float ax = qx > 0.f ? qx : 0.f, ay = qy > 0.f ? qy : 0.f;
            float ins = qx > qy ? qx : qy;
            if (ins > 0.f) ins = 0.f;
            return -(sqrtf(ax * ax + ay * ay) + ins - rad);
        };
        const size_t n = (size_t)pw * (size_t)ph;
        std::vector<BYTE> out(n * 4, 0);
        auto bil = [&](const std::vector<float>& a, int c, size_t i) -> float {
            const float gx = geom->sx[c][i], gy = geom->sy[c][i];
            const int x0 = (int)gx, y0 = (int)gy;
            const int x1 = (std::min)(x0 + 1, rw - 1), y1 = (std::min)(y0 + 1, rh - 1);
            const float tx = gx - x0, ty = gy - y0;
            const size_t i00 = (size_t)y0 * rw + x0, i10 = (size_t)y0 * rw + x1;
            const size_t i01 = (size_t)y1 * rw + x0, i11 = (size_t)y1 * rw + x1;
            const float a0 = a[i00] + (a[i10] - a[i00]) * tx;
            const float a1 = a[i01] + (a[i11] - a[i01]) * tx;
            return a0 + (a1 - a0) * ty;
        };
        auto shadeRows = [&](int yb, int ye) {
        for (int y = yb; y < ye; ++y) {
            for (int x = 0; x < pw; ++x) {
                const size_t i = (size_t)y * pw + x;
                const float m = geom->m[i];
                if (m <= 0.001f) continue;
                const float lin[3] = { bil(er, 0, i), bil(eg, 1, i), bil(eb, 2, i) };
                float col[3];
                for (int c = 0; c < 3; ++c) {
                    float v = geom->A[c][i] * GlassLinearToSrgb(lin[c]) + geom->B[c][i];
                    col[c] = v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
                }
                float n0 = 0.06711056f * (float)x + 0.00583715f * (float)y;
                n0 -= floorf(n0);
                float n1 = 52.9829189f * n0;
                n1 -= floorf(n1);
                const float dn = n1 - 0.5f;
                BYTE* q = &out[i * 4];
                auto toByte = [&](float v) { return (BYTE)(std::max)(0.f, (std::min)(v * m * 255.f + 0.5f + dn, 255.f)); };
                q[0] = toByte(col[2]); q[1] = toByte(col[1]); q[2] = toByte(col[0]);
                q[3] = (BYTE)(std::max)(0.f, (std::min)(m * 255.f + 0.5f, 255.f));
            }
        }
        };
        GlassParallelItems(ph, 8, shadeRows);
        ComPtr<IWICBitmap> bmp;
        if (FAILED(g_wic->CreateBitmapFromMemory(pw, ph, GUID_WICPixelFormat32bppPBGRA, (UINT)(pw * 4), (UINT)out.size(), out.data(), &bmp))) return false;
        cacheBmp[previewBg] = bmp;
        cacheKey[previewBg] = kb;
    }

    // No drop shadow: the menu is defined only by its glass body and bright glass rim.
    // A software WIC target creates a fresh D2D bitmap (and copies the pixels) for every
    // CreateBitmapFromWicBitmap call.  Keep that binding while the same cached lens and
    // render target are alive; this is the common per-frame path while wallpaper cards
    // travel under the sidebar.
    struct LensD2DEntry { ComPtr<IWICBitmap> wic; ID2D1RenderTarget* rt; ComPtr<ID2D1Bitmap> d2d; };
    static std::vector<LensD2DEntry> lensD2D;
    ID2D1Bitmap* d2b = nullptr;
    for (const auto& e : lensD2D) {
        if (e.wic.Get() == cacheBmp[previewBg].Get() && e.rt == g_rt.Get()) { d2b = e.d2d.Get(); break; }
    }
    if (!d2b) {
        if (lensD2D.size() > 12) lensD2D.clear();
        LensD2DEntry e;
        e.wic = cacheBmp[previewBg];
        e.rt = g_rt.Get();
        if (FAILED(g_rt->CreateBitmapFromWicBitmap(e.wic.Get(), nullptr, &e.d2d))) return false;
        d2b = e.d2d.Get();
        lensD2D.push_back(std::move(e));
    }
    g_rt->DrawBitmap(d2b, rc, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    return true;
}


// Menu material: the existing PopupGlass parameters and the sidebar-inclusive backdrop.
static ComPtr<IWICBitmap> g_popupGlassBmp[3];
static std::wstring g_popupGlassKey[3];
static bool DrawPopupLiquidGlass(const D2D1_RECT_F& rc, float radius, int previewBg) {
    return DrawLiquidGlassCore(rc, radius, previewBg, g_pg, (bool)g_pgLoaded, L"popup",
                               g_bgPixels, g_bgStride, g_bgW, g_bgH,
                               g_popupGlassBmp, g_popupGlassKey);
}

// Left floating sidebar: same optics, independent settings and cache.  Its input is the
// page-only snapshot, taken before any sidebar pixels are drawn, so it cannot self-sample.
static ComPtr<IWICBitmap> g_sidebarGlassBmp[3];
static std::wstring g_sidebarGlassKey[3];
static bool DrawSidebarLiquidGlass(const D2D1_RECT_F& rc, float radius, int previewBg) {
    return DrawLiquidGlassCore(rc, radius, previewBg, g_sbg, (bool)g_sbgLoaded, L"sidebar",
                               g_sidebarBgPixels, g_sidebarBgStride, g_sidebarBgW, g_sidebarBgH,
                               g_sidebarGlassBmp, g_sidebarGlassKey);
}
