// Wallpaper-page popup menus: real liquid glass over the app's own rendered pixels.
// Included by main.cpp after the shared blur helpers.  The optics follow the lock-screen
// password capsule: rounded-rect SDF, edge-ring refraction, RGB dispersion, soft shoulder,
// directional rim light and dither.  Colour comes from the actual page behind the menu.

// Slot 0 is the real popup over the app's pixels. Slots 1/2 are the developer-only
// read-only material previews over white / the geometric test picture.
static ComPtr<IWICBitmap> g_popupGlassBmp[3];
static std::wstring g_popupGlassKey[3];

static bool DrawPopupLiquidGlass(const D2D1_RECT_F& rc, float radius, int previewBg) {
    if (g_bgOnly) return false;
    const float lw = rc.right - rc.left, lh = rc.bottom - rc.top;
    if (lw < 8.f || lh < 8.f || !g_wic || !g_rt) return false;
    if (previewBg == 0 && (g_bgPixels.empty() || g_bgW <= 0 || g_bgH <= 0)) return false;
    if (previewBg < 0 || previewBg > 2) return false;
    const float S = g_scale;
    const int pw = (std::max)(8, (int)lroundf(lw * S));
    const int ph = (std::max)(8, (int)lroundf(lh * S));
    if (pw > 1200 || ph > 1600) return false;

    // Invalidate the cached lens whenever anything behind it changes (wallpaper preview,
    // page content, size, DPI) or any independent material knob moves.
    unsigned int bh = 2166136261u;
    const int hpad = (int)ceilf(72.f * S);
    const int hx0 = (std::max)(0, (int)floorf(rc.left * S) - hpad), hx1 = (std::min)(g_bgW, (int)ceilf(rc.right * S) + hpad);
    const int hy0 = (std::max)(0, (int)floorf(rc.top * S) - hpad), hy1 = (std::min)(g_bgH, (int)ceilf(rc.bottom * S) + hpad);
    if (previewBg == 0) {
        for (int y = hy0; y < hy1; y += 2)
            for (int x = hx0; x < hx1; x += 2) {
                const BYTE* q = &g_bgPixels[(size_t)y * g_bgStride + (size_t)x * 4];
                bh = (bh ^ q[0]) * 16777619u; bh = (bh ^ q[1]) * 16777619u; bh = (bh ^ q[2]) * 16777619u;
            }
    }
    wchar_t kb[512];
        int kn = swprintf_s(kb, L"popup8|%d|%d|%.3f|%.2f|rw%d", pw, ph, S, radius, g_pg.rimWidth);
    auto keyPart = [&](int v) {
        if (kn > 0 && kn < 500) kn += swprintf_s(kb + kn, (size_t)(512 - kn), L"|%d", v);
    };
    keyPart(g_pg.blur); keyPart(g_pg.refract); keyPart(g_pg.bend); keyPart(g_pg.dispersion);
    keyPart(g_pg.height); keyPart(g_pg.edge); keyPart(g_pg.tint); keyPart(g_pg.tintDark);
        keyPart(g_pg.whiteMask); keyPart(g_pg.lift); keyPart(g_pg.bias); keyPart(g_pg.rimLight); keyPart(g_pg.rimDark);
    keyPart(g_pg.glare); keyPart(g_pg.top); keyPart(g_pg.dim); keyPart((int)g_pgLoaded); keyPart(previewBg);
    keyPart((int)floorf(rc.left * S)); keyPart((int)floorf(rc.top * S));
    if (kn > 0 && kn < 500) swprintf_s(kb + kn, (size_t)(512 - kn), L"|%08X", bh);

    if (g_popupGlassKey[previewBg] != kb || !g_popupGlassBmp[previewBg]) {
        const float blurSigma = (std::max)(0.0f, (float)g_pg.blur * S);
        // "背景模糊 sigma" really is a Gaussian standard deviation.  A single box
        // (the old code) is a flat, square-edged kernel: it ghosts sharp edges into
        // hard bands and its variance is only r(r+1)/3, far less than sigma^2.
        // Use three successive separable box blurs instead.  Their variances add,
        // so by the central limit theorem the result is a smooth, nearly Gaussian
        // kernel; choose the three integer radii nearest to the requested sigma.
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
        // The droplet rim is a stronger, more compact lens than the old gentle sheet.
        // Reserve enough source pixels for its full displacement before edge clamping.
        const float dropBendK = 3.f;
        const int maxBendPx = (int)ceilf((float)g_pg.bend * dropBendK * S);
        // The ROI must contain the complete kernel support on every side plus the
        // largest refraction offset, otherwise clamped borders bleed back into the lens.
        const int margin = maxBendPx + blurSupport + 4;
        const int rw = pw + margin * 2, rh = ph + margin * 2;
        const int ax0 = (int)floorf(rc.left * S) - margin, ay0 = (int)floorf(rc.top * S) - margin;
        const size_t rn = (size_t)rw * (size_t)rh;
        std::vector<float> er(rn), eg(rn), eb(rn), tmp(rn);
        for (int y = 0; y < rh; ++y) {
            int sy = ay0 + y;
            if (previewBg == 0) sy = sy < 0 ? 0 : (sy >= g_bgH ? g_bgH - 1 : sy);
            for (int x = 0; x < rw; ++x) {
                int sx = ax0 + x;
                if (previewBg == 0) sx = sx < 0 ? 0 : (sx >= g_bgW ? g_bgW - 1 : sx);
                const size_t k = (size_t)y * rw + x;
                if (previewBg == 1) {
                    er[k] = 1.f; eg[k] = 1.f; eb[k] = 1.f;
                } else if (previewBg == 2) {
                    // Same generator as the geometric half drawn behind the menu.
                    DebugGeoPixel(sx, sy, er[k], eg[k], eb[k]);
                } else {
                    const BYTE* q = &g_bgPixels[(size_t)sy * g_bgStride + (size_t)sx * 4];
                    const float a = (float)q[3] * (1.f / 255.f);
                    const float inv = a > 0.001f ? 1.f / (a * 255.f) : 0.f;
                    er[k] = (float)q[2] * inv; eg[k] = (float)q[1] * inv; eb[k] = (float)q[0] * inv;
                }
            }
        }
        // Match the search preview: mix in linear light and encode the sampled colours back
        // to sRGB before the white veil.  This keeps high Gaussian settings luminous.
        for (size_t i = 0; i < rn; ++i) {
            er[i] = GlassSrgbToLinear(er[i]);
            eg[i] = GlassSrgbToLinear(eg[i]);
            eb[i] = GlassSrgbToLinear(eb[i]);
        }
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
        const float bevel = g_pg.edge > 0 ? (float)g_pg.edge * S : (float)g_pg.height * S * 2.5f;
        const float bevelField = (std::max)(2.f, (std::min)(bevel, (std::min)((float)pw, (float)ph) * 0.45f));
        // Refraction is confined to the perimeter ring.  The strength ceiling is higher
        // than before, while the max-bend control still bounds the physical displacement.
        // The optical ring is the outer skin of the bevel, not its whole thickness.
        const float ringField = (std::max)(2.f, (std::min)(bevelField * 0.6f, (std::min)((float)pw, (float)ph) * 0.24f));
        const float refractK = (std::max)(0.1f, (std::min)((float)g_pg.refract / 32.f, 3.5f));
        float amp = ringField * 0.45f * refractK;
        const float maxOff = (float)g_pg.bend * dropBendK * S;
        if (amp > maxOff) amp = maxOff;
        const float disp = (float)g_pg.dispersion / 100.f;
        const float rimK = (float)g_pg.rimLight / 100.f, rimDarkK = (float)g_pg.rimDark / 100.f;

        const size_t n = (size_t)pw * (size_t)ph;
        std::vector<BYTE> out(n * 4, 0);
        for (int y = 0; y < ph; ++y) {
            const float fy = y + 0.5f;
            for (int x = 0; x < pw; ++x) {
                const size_t i = (size_t)y * pw + x;
                const float fx = x + 0.5f;
                const float d0 = sd(fx, fy);
                float m = d0 + 0.5f; m = m < 0.f ? 0.f : (m > 1.f ? 1.f : m);
                if (m <= 0.001f) continue;
                float ddx = sd(fx + 1.f, fy) - sd(fx - 1.f, fy);
                float ddy = sd(fx, fy + 1.f) - sd(fx, fy - 1.f);
                const float dl = sqrtf(ddx * ddx + ddy * ddy);
                if (dl > 1e-6f) { ddx /= dl; ddy /= dl; }
                float tt = 1.f - d0 / ringField;
                tt = tt < 0.f ? 0.f : (tt > 1.f ? 1.f : tt);
                // Strong, compact water-drop rim: the outer edge bends sharply along the
                // rounded-rect normal, then falls to exactly zero toward the interior.
                // There is no whole-surface pull, so the centre stays optically flat.
                const float prof = tt > 0.f ? powf(tt, 2.2f) : 0.f;
                const float ox = ddx * prof * amp;
                const float oy = ddy * prof * amp;
                float cr = 0.9f, cg = 0.92f, cb = 0.95f, j1, j2;
                sampleAt(margin + fx + ox * (1.f + disp), margin + fy + oy * (1.f + disp), cr, j1, j2);
                sampleAt(margin + fx + ox, margin + fy + oy, j1, cg, j2);
                sampleAt(margin + fx + ox * (1.f - disp), margin + fy + oy * (1.f - disp), j1, j2, cb);
                cr = GlassLinearToSrgb(cr);
                cg = GlassLinearToSrgb(cg);
                cb = GlassLinearToSrgb(cb);
                // The interior is the colourless Gaussian blur, followed by ONE pure white
                // veil whose opacity is the "White mask (%)" slider.  There is no coloured
                // tint, brightness lift, glare wash or top sheen.  The veil stays inside
                // the glass mask; the thin specular rim is still added separately below.
                const float whiteMask = (std::max)(0.f, (std::min)((float)g_pg.whiteMask / 100.f, 1.f));
                float r = cr + (1.f - cr) * whiteMask;
                float g = cg + (1.f - cg) * whiteMask;
                float b = cb + (1.f - cb) * whiteMask;
                const float facing = ddx * 0.6f + ddy * 0.8f;
                const float lit = facing > 0.f ? facing : 0.f;
                const float back = facing < 0.f ? -facing : 0.f;
                const float dpx = d0 > 0.f ? d0 : 0.f;
                // A faint cool well just inside the perimeter gives the specular rim
                // something to sit against without tinting the clear centre.
                const float rimWidthPx = (float)g_pg.rimWidth * 0.1f;
                const float edgeWell = rimWidthPx > 0.f ? expf(-dpx / (rimWidthPx * 2.18f * S)) : 0.f;
                r *= 1.f - 0.130f * edgeWell;
                g *= 1.f - 0.112f * edgeWell;
                b *= 1.f - 0.082f * edgeWell;
                const float band = rimWidthPx > 0.f ? expf(-dpx / (rimWidthPx * S)) : 0.f;
                float wt = 1.f - dpx / (0.9f * bevelField);
                const float wide = wt > 0.f ? wt * wt * wt : 0.f;
                // Four-sided specular hairline, matching the lock-screen input capsule:
                // the full rounded perimeter catches light, with only a faint directional bias.
                const float hi = band * rimK * 0.9f * 1.7f * (0.88f + 0.12f * lit * lit) + wide * rimK * 0.14f;
                r += (1.f - r) * hi; g += (1.f - g) * hi; b += (1.f - b) * hi;
                const float lo = powf(back, 1.8f) * wide * rimDarkK * 0.16f;
                r *= 1.f - lo; g *= 1.f - lo; b *= 1.f - lo;
                r = r < 0.f ? 0.f : (r > 1.f ? 1.f : r);
                g = g < 0.f ? 0.f : (g > 1.f ? 1.f : g);
                b = b < 0.f ? 0.f : (b > 1.f ? 1.f : b);
                float n0 = 0.06711056f * (float)x + 0.00583715f * (float)y;
                n0 -= floorf(n0);
                float n1 = 52.9829189f * n0;
                n1 -= floorf(n1);
                const float dn = n1 - 0.5f;
                BYTE* q = &out[i * 4];
                auto toByte = [&](float v) { return (BYTE)(std::max)(0.f, (std::min)(v * m * 255.f + 0.5f + dn, 255.f)); };
                q[0] = toByte(b); q[1] = toByte(g); q[2] = toByte(r);
                q[3] = (BYTE)(std::max)(0.f, (std::min)(m * 255.f + 0.5f, 255.f));
            }
        }
        ComPtr<IWICBitmap> bmp;
        if (FAILED(g_wic->CreateBitmapFromMemory(pw, ph, GUID_WICPixelFormat32bppPBGRA, (UINT)(pw * 4), (UINT)out.size(), out.data(), &bmp))) return false;
        g_popupGlassBmp[previewBg] = bmp;
        g_popupGlassKey[previewBg] = kb;
    }

    // No drop shadow: the menu is defined only by its glass body and bright glass rim.
    ComPtr<ID2D1Bitmap> d2b;
    if (FAILED(g_rt->CreateBitmapFromWicBitmap(g_popupGlassBmp[previewBg].Get(), nullptr, &d2b))) return false;
    g_rt->DrawBitmap(d2b.Get(), rc, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    return true;
}
